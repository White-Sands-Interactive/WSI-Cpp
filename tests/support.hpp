#pragma once

// Shared by the test programs. Each program includes it once.

#include "websocket.hpp"
#include "wsi/agent_player.hpp"

#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;

#define CHECK(...)                                                                                        \
    do {                                                                                                  \
        if (!(__VA_ARGS__)) {                                                                             \
            throw std::runtime_error(std::string(#__VA_ARGS__) + " failed at " + __FILE__ + ":" +         \
                                     std::to_string(__LINE__));                                           \
        }                                                                                                 \
    } while (0)

template <typename Fn>
void test(const char* name, Fn fn) {
    try {
        fn();
        std::cout << "ok " << name << "\n";
    } catch (const std::exception& ex) {
        std::cout << "FAIL " << name << "\n  " << ex.what() << "\n";
        ++g_failed;
    }
}

class Pawn : public wsi::Player {
 public:
    Pawn() {
        bind_see(&Pawn::see);
        bind(&Pawn::move, "move", "Move", wsi::names("dx"));
    }
    wsi::Json see() { return wsi::Json::object(); }
    wsi::Json move(int dx) { return wsi::Json{{"dx", dx}}; }
};

class FakePlatform {
 public:
    explicit FakePlatform(wsi::Json hello_err = nullptr) : hello_err_(std::move(hello_err)) {
        server_ = std::make_unique<wsi::net::WsServer>([this](const std::shared_ptr<wsi::net::WsConnection>& conn) {
            {
                std::lock_guard lock(mu_);
                sockets_.push_back(conn);
            }
            conn->on_text([this, conn](const std::string& text) {
                const wsi::Json envelope = wsi::Json::parse(text);
                {
                    std::lock_guard lock(mu_);
                    received_.push_back(envelope);
                }
                const std::string kind = envelope.value("type", "");
                if (kind == "hello") {
                    wsi::Json reply;
                    {
                        std::lock_guard lock(mu_);
                        reply = hello_err_;
                    }
                    if (!reply.is_null()) {
                        reply["type"] = "hello_err";
                        conn->send_text(reply.dump());
                    } else {
                        conn->send_text(wsi::Json{{"type", "hello_ok"},
                                                  {"accountName", "fake"},
                                                  {"protocolVersion", wsi::kProtocolVersion}}
                                            .dump());
                    }
                } else if (kind == "start_session" && !start_error_.empty()) {
                    conn->send_text(wsi::Json{{"type", "error"},
                                              {"sessionId", envelope.at("sessionId")},
                                              {"message", start_error_}}
                                        .dump());
                } else if (kind == "start_session") {
                    wsi::Json reply{{"type", "session_started"}, {"sessionId", envelope.at("sessionId")}};
                    {
                        std::lock_guard lock(mu_);
                        if (relationships_.is_array()) reply["relationships"] = relationships_;
                    }
                    conn->send_text(reply.dump());
                } else if (kind == "resume_session") {
                    bool forget = false;
                    bool drop = false;
                    bool ignore = false;
                    {
                        std::lock_guard lock(mu_);
                        forget = forget_sessions_;
                        drop = drop_resumes_ > 0;
                        if (drop) --drop_resumes_;
                        ignore = ignore_resumes_ > 0;
                        if (ignore) --ignore_resumes_;
                    }
                    if (ignore) return;
                    if (drop) {
                        conn->abort();
                    } else if (forget) {
                        conn->send_text(wsi::Json{{"type", "resume_err"},
                                                  {"sessionId", envelope.at("sessionId")},
                                                  {"message", "Session cannot be resumed"}}
                                            .dump());
                    } else {
                        conn->send_text(
                            wsi::Json{{"type", "session_resumed"}, {"sessionId", envelope.at("sessionId")}}.dump());
                    }
                } else if (kind == "stop_session") {
                    conn->send_text(wsi::Json{{"type", "session_stopped"}, {"sessionId", envelope.at("sessionId")}}.dump());
                } else if (kind == "ping") {
                    conn->send_text(wsi::Json{{"type", "pong"}, {"id", envelope.at("id")}}.dump());
                }
            });
        });
    }

    ~FakePlatform() {
        if (server_) server_->close();
    }

    std::string url() const { return "ws://127.0.0.1:" + std::to_string(server_->port()); }

    std::vector<wsi::Json> received() const {
        std::lock_guard lock(mu_);
        return received_;
    }

    void abort_first() {
        std::lock_guard lock(mu_);
        CHECK(!sockets_.empty());
        sockets_.front()->abort();
    }

    void send_latest(const std::string& text) {
        std::lock_guard lock(mu_);
        CHECK(!sockets_.empty());
        sockets_.back()->send_text(text);
    }

    std::size_t socket_count() const {
        std::lock_guard lock(mu_);
        return sockets_.size();
    }

    void set_relationships(wsi::Json relationships) {
        std::lock_guard lock(mu_);
        relationships_ = std::move(relationships);
    }

    /// Refuse every start_session with this message. Set before the first start.
    void refuse_starts(std::string message) { start_error_ = std::move(message); }

    /// Refuse every login from now on.
    void refuse_logins(const std::string& code, const std::string& message) {
        std::lock_guard lock(mu_);
        hello_err_ = wsi::Json{{"code", code}, {"message", message}};
    }

    /// Drop this many sockets when they ask to resume.
    void drop_resumes(int count) {
        std::lock_guard lock(mu_);
        drop_resumes_ = count;
    }

    /// Leave this many resumes unanswered.
    void ignore_resumes(int count) {
        std::lock_guard lock(mu_);
        ignore_resumes_ = count;
    }

    void forget_sessions() {
        std::lock_guard lock(mu_);
        forget_sessions_ = true;
    }

 private:
    wsi::Json hello_err_;
    wsi::Json relationships_;
    bool forget_sessions_ = false;
    int drop_resumes_ = 0;
    int ignore_resumes_ = 0;
    std::string start_error_;
    mutable std::mutex mu_;
    std::vector<wsi::Json> received_;
    std::vector<std::shared_ptr<wsi::net::WsConnection>> sockets_;
    std::unique_ptr<wsi::net::WsServer> server_;
};

[[maybe_unused]] void wait_until(const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace
