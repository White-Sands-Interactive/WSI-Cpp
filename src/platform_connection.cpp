#include "platform_connection.hpp"

#include "log.hpp"
#include "uuid.hpp"
#include "websocket.hpp"
#include "wsi/error.hpp"
#include "wsi/protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace wsi {
namespace {
constexpr int kHeartbeatMs = 15000;
constexpr int kPongTimeoutMs = 10000;
constexpr int kMaxReconnectAttempts = 8;
}  // namespace

struct PlatformConnection::Waiter {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::exception_ptr error;
    Json envelope = Json::object();
    int timeout_ms = 15000;
    std::string key;
    std::string kind;
};

struct PlatformConnection::State {
    net::WsClient ws;
    std::mutex mu;
    std::condition_variable cv;
    std::thread net;
    std::thread heartbeat;
    std::mutex heartbeat_mu;
    std::condition_variable heartbeat_cv;
    bool heartbeat_stop = false;
    std::string pending_pong;
    std::mutex send_mu;
    std::vector<Json> outbox;
    std::mutex pending_mu;
    std::unordered_map<std::string, std::shared_ptr<Waiter>> pending;
    std::mutex ready_mu;
    std::condition_variable ready_cv;
    bool ready = false;
    std::exception_ptr ready_error;
    std::atomic<bool> closed{false};
    /// Set while this socket is asking to resume its sessions.
    std::atomic<bool> resuming{false};
    bool ever_connected = false;
    bool net_started = false;
    int reconnect_attempt = 0;
};

PlatformConnection::PlatformConnection(
    std::string url, std::string platform_key, Logger logger, std::function<void(const Json&)> on_envelope,
    std::function<void()> on_disconnect, std::function<void()> on_reconnect,
    std::function<void(std::exception_ptr)> on_error,
    std::function<std::vector<std::pair<std::string, std::string>>()> sessions,
    std::function<void(const std::string& session_id, const std::string& message)> on_session_lost,
    std::function<void(const std::string& reason)> on_give_up)
    : url_(std::move(url)),
      platform_key_(std::move(platform_key)),
      client_id_(uuid_v4()),
      logger_(std::move(logger)),
      on_envelope_(std::move(on_envelope)),
      on_disconnect_(std::move(on_disconnect)),
      on_reconnect_(std::move(on_reconnect)),
      on_error_(std::move(on_error)),
      sessions_(std::move(sessions)),
      on_session_lost_(std::move(on_session_lost)),
      on_give_up_(std::move(on_give_up)),
      state_(std::make_unique<State>()) {}

PlatformConnection::~PlatformConnection() { close(); }

void PlatformConnection::connect() {
    if (state_->closed) throw std::runtime_error("Platform connection is closed");
    if (!state_->net_started) {
        state_->net_started = true;
        state_->net = std::thread([this] { net_main(); });
    }
    std::unique_lock lock(state_->ready_mu);
    state_->ready_cv.wait(lock, [&] { return state_->ready; });
    if (state_->ready_error) std::rethrow_exception(state_->ready_error);
}

void PlatformConnection::send(const Json& envelope) {
    std::lock_guard lock(state_->send_mu);
    if (state_->ws.is_open()) {
        try {
            state_->ws.send_text(envelope.dump());
            return;
        } catch (...) {
            const std::string type = envelope.value("type", "");
            if (type == "mcp" || type == "ping") state_->outbox.push_back(envelope);
            return;
        }
    }
    const std::string type = envelope.value("type", "");
    if (type == "mcp" || type == "ping") {
        state_->outbox.push_back(envelope);
        return;
    }
    throw std::runtime_error("Not connected to platform");
}

std::shared_ptr<PlatformConnection::Waiter> PlatformConnection::begin_wait(const std::string& session_id,
                                                                           const std::string& kind, int timeout_ms) {
    auto waiter = std::make_shared<Waiter>();
    waiter->timeout_ms = timeout_ms;
    waiter->key = key_for(session_id, kind);
    waiter->kind = kind;
    std::lock_guard lock(state_->pending_mu);
    state_->pending[waiter->key] = waiter;
    return waiter;
}

void PlatformConnection::wait(const std::shared_ptr<Waiter>& waiter) {
    {
        std::unique_lock lock(waiter->mu);
        if (!waiter->cv.wait_for(lock, std::chrono::milliseconds(waiter->timeout_ms), [&] { return waiter->done; })) {
            lock.unlock();
            std::lock_guard pending_lock(state_->pending_mu);
            auto found = state_->pending.find(waiter->key);
            if (found != state_->pending.end() && found->second == waiter) state_->pending.erase(found);
            std::lock_guard again(waiter->mu);
            if (!waiter->done) throw std::runtime_error("Timed out waiting for session " + waiter->kind);
        }
        if (waiter->error) std::rethrow_exception(waiter->error);
    }
}

void PlatformConnection::cancel_wait(const std::string& session_id, const std::string& kind) {
    settle(key_for(session_id, kind), nullptr, std::make_exception_ptr(std::runtime_error("platform connection closed")));
}

std::shared_ptr<detail::SessionMuxTransport> PlatformConnection::create_transport(const std::string& session_id) {
    return std::make_shared<detail::SessionMuxTransport>(session_id, [this](const Json& envelope) { send(envelope); });
}

void PlatformConnection::close() {
    if (!state_) return;
    {
        std::lock_guard lock(state_->mu);
        state_->closed = true;
        state_->cv.notify_all();
    }
    stop_heartbeat();
    state_->ws.abort();
    if (state_->net.joinable()) state_->net.join();
    fail_waiters(std::make_exception_ptr(std::runtime_error("platform connection closed")));
}

void PlatformConnection::net_main() {
    try {
        hello();
        state_->ever_connected = true;
        state_->reconnect_attempt = 0;
        {
            std::lock_guard lock(state_->ready_mu);
            state_->ready = true;
        }
        state_->ready_cv.notify_all();
    } catch (...) {
        {
            std::lock_guard lock(state_->ready_mu);
            state_->ready = true;
            state_->ready_error = std::current_exception();
        }
        state_->ready_cv.notify_all();
        return;
    }

    start_heartbeat();
    while (!state_->closed) {
        std::optional<std::string> text;
        try {
            text = state_->ws.read_text();
        } catch (...) {
            text.reset();
        }
        if (!text) {
            stop_heartbeat();
            if (state_->closed || !state_->ever_connected) {
                fail_waiters(std::make_exception_ptr(std::runtime_error("platform connection closed")));
                return;
            }
            if (!reconnect()) return;
            continue;
        }
        try {
            dispatch(Json::parse(*text));
        } catch (const std::exception& ex) {
            if (on_error_) on_error_(std::make_exception_ptr(std::runtime_error(ex.what())));
        }
    }
}

void PlatformConnection::hello() {
    state_->ws.connect(url_);
    // close() may have run while this socket was still connecting, too early to abort it.
    if (state_->closed) {
        state_->ws.abort();
        throw std::runtime_error("platform connection closed");
    }
    state_->ws.send_text(Json{{"type", "hello"},
                              {"platformKey", platform_key_},
                              {"clientId", client_id_},
                              {"protocolVersion", kProtocolVersion},
                              {"sdkVersion", kSdkVersion}}
                             .dump());
    auto text = state_->ws.read_text();
    if (!text) throw std::runtime_error("platform connection closed before hello");
    const Json envelope = Json::parse(*text);
    const std::string type = envelope.value("type", "");
    if (type == "hello_err") {
        state_->closed = true;
        const std::string message = envelope.value("message", "hello failed");
        if (envelope.value("code", "") == "PROTOCOL") throw ProtocolVersionError(message);
        throw PlatformAuthError(message);
    }
    if (type != "hello_ok") throw std::runtime_error("platform connection closed before hello");
    flush_outbox();
}

bool PlatformConnection::reconnect() {
    if (on_disconnect_) on_disconnect_();
    while (!state_->closed) {
        if (state_->reconnect_attempt >= kMaxReconnectAttempts) {
            const std::string reason = "Could not reconnect to the platform";
            give_up(std::make_exception_ptr(ConnectionLostError(reason)), reason);
            return false;
        }
        int delay = 250;
        for (int i = 0; i < state_->reconnect_attempt; ++i) delay = std::min(delay * 2, kSessionResumeGraceMs);
        delay = std::min(delay, kSessionResumeGraceMs);
        state_->reconnect_attempt += 1;
        log_line(logger_, "warn", "platform connection dropped; retrying in " + std::to_string(delay) + "ms");
        {
            std::unique_lock lock(state_->mu);
            if (state_->cv.wait_for(lock, std::chrono::milliseconds(delay), [&] { return state_->closed.load(); })) {
                return false;
            }
        }
        bool greeted = false;
        try {
            hello();
            greeted = true;
            state_->reconnect_attempt = 0;
            // The heartbeat also ends a resume the platform never answers.
            state_->resuming = true;
            start_heartbeat();
            resume_sessions();
            state_->resuming = false;
            if (on_reconnect_) on_reconnect_();
            return true;
        } catch (const PlatformAuthError& refused) {
            give_up(std::current_exception(), refused.what());
            return false;
        } catch (const ProtocolVersionError& refused) {
            give_up(std::current_exception(), refused.what());
            return false;
        } catch (...) {
            // Drop the socket this attempt opened before trying again.
            stop_heartbeat();
            state_->resuming = false;
            state_->ws.abort();
            if (state_->closed) return false;
            if (greeted && on_disconnect_) on_disconnect_();
        }
    }
    return false;
}

/// Reconnecting stopped for good: out of attempts, or the platform refused the login.
void PlatformConnection::give_up(std::exception_ptr error, const std::string& reason) {
    state_->closed = true;
    if (on_error_) on_error_(error);
    if (on_give_up_) on_give_up_(reason);
    fail_waiters(error);
}

void PlatformConnection::resume_sessions() {
    const auto sessions = sessions_ ? sessions_() : std::vector<std::pair<std::string, std::string>>{};
    for (const auto& [session_id, session_token] : sessions) {
        const auto waiter = begin_wait(session_id, "resume");
        send(Json{{"type", "resume_session"}, {"sessionId", session_id}, {"sessionToken", session_token}});
        while (!state_->closed) {
            {
                std::lock_guard lock(waiter->mu);
                if (waiter->done) {
                    if (waiter->error) std::rethrow_exception(waiter->error);
                    break;
                }
            }
            auto text = state_->ws.read_text();
            if (!text) throw std::runtime_error("platform connection closed");
            dispatch(Json::parse(*text));
        }
    }
}

void PlatformConnection::dispatch(const Json& envelope) {
    const std::string type = envelope.value("type", "");
    if (type == "pong") {
        std::lock_guard lock(state_->heartbeat_mu);
        if (state_->pending_pong == envelope.value("id", "")) {
            state_->pending_pong.clear();
            state_->heartbeat_cv.notify_all();
        }
        return;
    }
    const std::string session_id = envelope.value("sessionId", "");
    // Seed relationships before start() wakes, so a later event cannot be overwritten by the ack.
    if (type == "session_started" && !session_id.empty()) {
        if (on_envelope_) on_envelope_(envelope);
        settle(key_for(session_id, "start"), &envelope, nullptr);
        return;
    }
    // The platform refused to start this session. Its message is the reason start() throws.
    if (type == "error" && !session_id.empty()) {
        settle(key_for(session_id, "start"), nullptr,
               std::make_exception_ptr(std::runtime_error(envelope.value("message", "session could not start"))));
    }
    // The platform no longer has this session. End it and keep resuming the others.
    if (type == "resume_err" && !session_id.empty()) {
        if (on_session_lost_) on_session_lost_(session_id, envelope.value("message", ""));
        settle(key_for(session_id, "resume"), &envelope, nullptr);
        return;
    }
    if (!session_id.empty()) {
        if (type == "session_stopped") {
            settle(key_for(session_id, "stop"), &envelope, nullptr);
        } else if (type == "session_resumed") {
            settle(key_for(session_id, "resume"), &envelope, nullptr);
        }
    }
    if (on_envelope_) on_envelope_(envelope);
}

void PlatformConnection::settle(const std::string& key, const Json* envelope, std::exception_ptr error) {
    std::shared_ptr<Waiter> waiter;
    {
        std::lock_guard lock(state_->pending_mu);
        auto found = state_->pending.find(key);
        if (found == state_->pending.end()) return;
        waiter = found->second;
        state_->pending.erase(found);
    }
    std::lock_guard lock(waiter->mu);
    if (waiter->done) return;
    waiter->done = true;
    waiter->error = std::move(error);
    if (envelope != nullptr) waiter->envelope = *envelope;
    waiter->cv.notify_all();
}

void PlatformConnection::fail_waiters(std::exception_ptr error) {
    std::vector<std::shared_ptr<Waiter>> waiters;
    {
        std::lock_guard lock(state_->pending_mu);
        for (auto& [key, waiter] : state_->pending) waiters.push_back(waiter);
        state_->pending.clear();
    }
    for (const auto& waiter : waiters) {
        std::lock_guard lock(waiter->mu);
        if (waiter->done) continue;
        waiter->done = true;
        waiter->error = error;
        waiter->cv.notify_all();
    }
}

void PlatformConnection::flush_outbox() {
    std::vector<Json> pending;
    {
        std::lock_guard lock(state_->send_mu);
        pending.swap(state_->outbox);
    }
    for (const auto& envelope : pending) send(envelope);
}

void PlatformConnection::start_heartbeat() {
    stop_heartbeat();
    std::lock_guard lock(state_->heartbeat_mu);
    if (state_->closed) return;
    state_->heartbeat_stop = false;
    state_->heartbeat = std::thread([this] {
        std::unique_lock lock(state_->heartbeat_mu);
        while (!state_->heartbeat_stop && !state_->closed) {
            if (state_->heartbeat_cv.wait_for(lock, std::chrono::milliseconds(kHeartbeatMs),
                                              [&] { return state_->heartbeat_stop || state_->closed; })) {
                return;
            }
            if (!state_->ws.is_open()) continue;
            if (state_->resuming) {
                log_line(logger_, "warn", "platform did not answer a resume");
                state_->ws.abort();
                continue;
            }
            const std::string id = uuid_v4();
            state_->pending_pong = id;
            lock.unlock();
            try {
                send(Json{{"type", "ping"}, {"id", id}});
            } catch (...) {
                lock.lock();
                continue;
            }
            lock.lock();
            if (!state_->heartbeat_cv.wait_for(lock, std::chrono::milliseconds(kPongTimeoutMs), [&] {
                    return state_->heartbeat_stop || state_->closed || state_->pending_pong != id;
                })) {
                if (state_->pending_pong == id) {
                    log_line(logger_, "warn", "platform heartbeat timed out");
                    state_->ws.abort();
                }
            }
        }
    });
}

void PlatformConnection::stop_heartbeat() {
    std::thread worker;
    {
        std::lock_guard lock(state_->heartbeat_mu);
        state_->heartbeat_stop = true;
        state_->pending_pong.clear();
        if (state_->heartbeat.joinable()) worker = std::move(state_->heartbeat);
    }
    state_->heartbeat_cv.notify_all();
    if (worker.joinable()) worker.join();
}

std::string PlatformConnection::key_for(const std::string& session_id, const std::string& kind) const {
    return "session:" + session_id + ":" + kind;
}

}  // namespace wsi
