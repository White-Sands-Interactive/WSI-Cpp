#include "wsi/agent_server.hpp"

#include "log.hpp"
#include "memory.hpp"
#include "platform_connection.hpp"
#include "turn_gate.hpp"
#include "uuid.hpp"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wsi {
namespace {

constexpr int kDefaultTurnTimeoutMs = 60000;
constexpr std::size_t kMaxSubgoalNotes = 5;

std::string trim_copy(std::string value) {
    auto space = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!value.empty() && space(static_cast<unsigned char>(value.front()))) value.erase(value.begin());
    while (!value.empty() && space(static_cast<unsigned char>(value.back()))) value.pop_back();
    return value;
}

bool is_hex_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_character_id(const std::string& id) {
    constexpr int kGroups[] = {8, 4, 4, 4, 12};
    std::size_t index = 0;
    for (int group = 0; group < 5; ++group) {
        if (group > 0) {
            if (index >= id.size() || id[index] != '-') return false;
            ++index;
        }
        for (int count = 0; count < kGroups[group]; ++count) {
            if (index >= id.size() || !is_hex_char(id[index])) return false;
            ++index;
        }
    }
    return index == id.size();
}

std::string quoted(const std::string& value) {
    std::string out = "\"";
    for (const unsigned char c : value) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

std::string require_player_id(const std::optional<std::string>& raw, bool required) {
    const std::string id = trim_copy(raw.value_or(""));
    if (id.empty()) {
        if (required) {
            throw std::runtime_error("playerId is required. Copy the character ID from the web app");
        }
        return "";
    }
    if (!is_character_id(id)) {
        throw std::runtime_error("playerId " + quoted(id) +
                                 " is not a character ID. Copy the ID from the character in the web app");
    }
    return id;
}

std::string join_instructions(const std::optional<std::string>& server, const std::optional<std::string>& start,
                              bool own) {
    if (own) return start && !start->empty() ? *start : "";
    const std::string base = server ? *server : default_agent_instructions();
    std::string joined;
    if (!base.empty()) joined = base;
    if (start && !start->empty()) {
        if (!joined.empty()) joined += "\n\n";
        joined += *start;
    }
    return joined;
}

std::string lower_ascii(std::string value) {
    for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}

std::string arg_string(const Json& args, const char* key) {
    if (!args.is_object() || !args.contains(key) || !args.at(key).is_string()) return "";
    return args.at(key).get<std::string>();
}

std::string arg_string_or(const Json& args, const char* key, const std::string& fallback) {
    if (!args.is_object() || !args.contains(key) || !args.at(key).is_string()) return fallback;
    return args.at(key).get<std::string>();
}

int arg_int(const Json& args, const char* key) {
    if (!args.is_object() || !args.contains(key) || !args.at(key).is_number()) return 0;
    return static_cast<int>(args.at(key).get<double>());
}

bool event_has_error(const Json& envelope) {
    if (!envelope.contains("error") || envelope.at("error").is_null()) return false;
    if (envelope.at("error").is_string()) return !envelope.at("error").get<std::string>().empty();
    if (envelope.at("error").is_boolean()) return envelope.at("error").get<bool>();
    if (envelope.at("error").is_number()) return envelope.at("error").get<double>() != 0;
    return true;
}

struct RelationshipBook {
    mutable std::mutex mu;
    std::map<std::string, Relationship> entries;
};

void remember_relationship(const std::shared_ptr<RelationshipBook>& book, Relationship relationship) {
    if (!book) return;
    const std::string key = lower_ascii(relationship.about);
    std::lock_guard lock(book->mu);
    book->entries[key] = std::move(relationship);
}

Relationship relationship_from_ack(const Json& item) {
    Relationship relationship;
    relationship.about = item.value("about", "");
    relationship.affinity = arg_int(item, "affinity");
    relationship.label = item.value("label", "");
    if (item.contains("note") && item.at("note").is_string()) relationship.note = item.at("note").get<std::string>();
    return relationship;
}

struct SubgoalList {
    mutable std::mutex mu;
    std::vector<Subgoal> items;
};

/// Keep the handle's list in step with the platform's subgoal board.
void apply_subgoal(SubgoalList& list, const AgentEvent& event) {
    if (event.error || !event.args) return;
    const std::string id = arg_string(*event.args, "id");
    if (id.empty()) return;
    std::lock_guard lock(list.mu);
    if (event.action == "add_subgoal") {
        list.items.push_back(Subgoal{id, trim_copy(arg_string(*event.args, "objective")), {}});
        return;
    }
    const auto found =
        std::find_if(list.items.begin(), list.items.end(), [&](const Subgoal& subgoal) { return subgoal.id == id; });
    if (found == list.items.end()) return;
    if (event.action == "complete_subgoal") {
        list.items.erase(found);
    } else if (event.action == "update_subgoal") {
        found->progress.push_back(trim_copy(arg_string(*event.args, "progress")));
        if (found->progress.size() > kMaxSubgoalNotes) found->progress.erase(found->progress.begin());
    }
}

TurnReport turn_report_from_wire(const Json& data) {
    TurnReport report;
    report.ok = data.value("ok", false);
    if (data.contains("error") && data.at("error").is_string()) report.error = data.at("error").get<std::string>();
    if (data.contains("action") && data.at("action").is_string()) report.action = data.at("action").get<std::string>();
    if (data.contains("args") && data.at("args").is_object()) report.args = data.at("args");
    if (data.contains("result")) report.result = data.at("result");
    report.attempts = data.value("attempts", 0);
    if (data.contains("attemptDetails") && data.at("attemptDetails").is_array()) {
        for (const auto& item : data.at("attemptDetails")) {
            if (!item.is_object()) continue;
            Attempt attempt;
            attempt.action = item.value("action", "");
            if (item.contains("args") && item.at("args").is_object()) attempt.args = item.at("args");
            attempt.error = item.value("error", "");
            report.attempt_details.push_back(std::move(attempt));
        }
    }
    if (data.contains("usage") && data.at("usage").is_object()) {
        TokenUsage usage;
        usage.prompt_tokens = data.at("usage").value("promptTokens", 0);
        usage.completion_tokens = data.at("usage").value("completionTokens", 0);
        report.usage = usage;
    }
    report.connection_lost = data.value("connectionLost", false);
    if (data.contains("steps") && data.at("steps").is_array()) {
        std::vector<Step> steps;
        for (const auto& item : data.at("steps")) {
            if (!item.is_object()) continue;
            Step step;
            step.action = item.value("action", "");
            if (item.contains("args") && item.at("args").is_object()) step.args = item.at("args");
            if (item.contains("result")) step.result = item.at("result");
            if (item.contains("error") && item.at("error").is_string()) step.error = item.at("error").get<std::string>();
            steps.push_back(std::move(step));
        }
        report.steps = std::move(steps);
    }
    return report;
}

AgentEvent event_from_wire(const Json& envelope) {
    AgentEvent event;
    event.session_id = envelope.value("sessionId", "");
    const std::string name = envelope.value("event", "");
    Json args = Json::object();
    const bool has_args = envelope.contains("args") && envelope.at("args").is_object();
    if (has_args) args = envelope.at("args");
    if (name == "action") {
        event.type = "action";
        event.action = envelope.value("action", "unknown");
        event.args = std::move(args);
        return event;
    }
    if (name == "retry") {
        event.type = "retry";
        event.action = envelope.value("action", "unknown");
        event.args = std::move(args);
        event.error = envelope.value("error", "action failed");
        return event;
    }
    if (name == "subgoal") {
        event.type = "subgoal";
        event.action = envelope.value("action", "unknown");
        event.args = std::move(args);
        if (envelope.contains("error") && envelope.at("error").is_string() &&
            !envelope.at("error").get<std::string>().empty()) {
            event.error = envelope.at("error").get<std::string>();
        }
        return event;
    }
    if (name == "memory") {
        event.type = "memory";
        event.about = arg_string(args, "about");
        event.note = arg_string(args, "note");
        return event;
    }
    if (name == "relationship") {
        event.type = "relationship";
        event.about = arg_string(args, "about");
        event.affinity = arg_int(args, "affinity");
        event.label = arg_string_or(args, "label", "stranger");
        event.change = arg_int(args, "change");
        event.because = arg_string(args, "because");
        return event;
    }
    event.type = "turnFailed";
    event.error = envelope.value("error", "turn failed");
    if (envelope.contains("action") && envelope.at("action").is_string() &&
        !envelope.at("action").get<std::string>().empty()) {
        event.action = envelope.at("action").get<std::string>();
    }
    if (has_args) event.args = std::move(args);
    return event;
}

}  // namespace

struct AbortSignal::State {
    std::mutex mu;
    bool aborted = false;
    std::string reason;
    int next_id = 1;
    std::vector<std::pair<int, std::function<void()>>> listeners;
};

AbortSignal::AbortSignal() : state_(std::make_shared<State>()) {}
AbortSignal::~AbortSignal() = default;

void AbortSignal::abort(const std::string& reason) {
    std::vector<std::function<void()>> listeners;
    {
        std::lock_guard lock(state_->mu);
        if (state_->aborted) return;
        state_->aborted = true;
        state_->reason = reason.empty() ? "turn aborted" : reason;
        for (const auto& [id, listener] : state_->listeners) listeners.push_back(listener);
    }
    for (const auto& listener : listeners) listener();
}

bool AbortSignal::aborted() const {
    std::lock_guard lock(state_->mu);
    return state_->aborted;
}

std::string AbortSignal::reason() const {
    std::lock_guard lock(state_->mu);
    return state_->aborted ? state_->reason : "";
}

Subscription AbortSignal::on_abort(std::function<void()> listener) {
    int id = 0;
    {
        std::lock_guard lock(state_->mu);
        id = state_->next_id++;
        state_->listeners.emplace_back(id, std::move(listener));
    }
    std::weak_ptr<State> weak = state_;
    return Subscription([weak, id] {
        auto state = weak.lock();
        if (!state) return;
        std::lock_guard lock(state->mu);
        std::erase_if(state->listeners, [&](const auto& item) { return item.first == id; });
    });
}

struct AgentServer::State : std::enable_shared_from_this<State> {
    struct Session {
        std::string id;
        std::string token;
        std::string name;
        std::shared_ptr<TurnGate> gate;
        std::shared_ptr<detail::SessionMcpServer> server;
        std::shared_ptr<detail::SessionMuxTransport> mux;
        std::mutex listener_mu;
        int next_listener = 1;
        std::vector<std::pair<int, EventListener>> listeners;
        bool platform_memory = false;
        std::shared_ptr<RelationshipBook> relationships;
        std::shared_ptr<SubgoalList> subgoals;
    };

    /// A request_turn() whose callback has not been delivered yet.
    struct Request {
        std::string session_id;
        std::thread::id thread;
    };

    std::string key;
    std::string url;
    std::optional<std::string> instructions;
    std::optional<int> turn_timeout_ms;
    Logger logger;
    bool memory_enabled = true;
    std::optional<std::string> memory_path;
    std::shared_ptr<InlinePlatform> inline_platform;
    std::shared_ptr<PlatformConnection> connection;
    std::shared_ptr<SessionMemory> memory;
    std::mutex mu;
    std::unordered_map<std::string, std::shared_ptr<Session>> sessions;
    /// Sessions that ended without stop(), with the error turn() throws.
    std::unordered_map<std::string, std::exception_ptr> ended;
    Executor invoke_on;
    std::mutex requests_mu;
    std::condition_variable requests_cv;
    std::vector<std::shared_ptr<Request>> requests;
    int next_listener = 1;
    std::vector<std::pair<int, EventListener>> listeners;
    /// Held while connecting, so start() may be called from several threads.
    std::mutex connect_mu;
    bool started = false;
    bool closing = false;

    void ensure_connected();
    void emit(const AgentEvent& event);
    void stop_session(const std::string& session_id);
    void end_session(const std::string& session_id, const std::string& raw_error);
    void lose_connection(const std::string& reason);
    void drop_session(const std::shared_ptr<Session>& session, std::exception_ptr error);
    std::shared_ptr<Session> take_session(const std::string& session_id, std::exception_ptr error);
    std::shared_ptr<Session> session_for_turn(const std::string& session_id);
    void wait_for_requests(const std::string& session_id = {});
    std::shared_ptr<SessionMemory> action_memory();
    void on_envelope(const Json& envelope);
    std::vector<std::pair<std::string, std::string>> resumable();
};

struct AgentHandle::Access {
    std::weak_ptr<AgentServer::State> server;
    std::string session_id;
    bool platform_memory = false;
    std::shared_ptr<RelationshipBook> relationships;
    std::shared_ptr<SubgoalList> subgoals;
    Executor invoke_on;
};

void AgentServer::State::ensure_connected() {
    std::lock_guard connecting(connect_mu);
    if (inline_platform || started) {
        started = true;
        return;
    }
    auto self = shared_from_this();
    auto next = std::make_shared<PlatformConnection>(
        url, key, logger, [self](const Json& envelope) { self->on_envelope(envelope); },
        [self] {
            AgentEvent event;
            event.type = "disconnected";
            self->emit(event);
        },
        [self] {
            AgentEvent event;
            event.type = "reconnected";
            self->emit(event);
        },
        [self](std::exception_ptr error) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& ex) {
                log_line(self->logger, "error", ex.what());
            } catch (...) {
            }
        },
        [self] { return self->resumable(); },
        [self](const std::string& session_id, const std::string& message) { self->end_session(session_id, message); },
        [self](const std::string& reason) { self->lose_connection(reason); });
    {
        std::lock_guard lock(mu);
        connection = next;
    }
    next->connect();
    started = true;
}

void AgentServer::State::emit(const AgentEvent& event) {
    if (event.type == "subgoal" && event.session_id) {
        std::shared_ptr<SubgoalList> subgoals;
        {
            std::lock_guard lock(mu);
            auto found = sessions.find(*event.session_id);
            if (found != sessions.end()) subgoals = found->second->subgoals;
        }
        if (subgoals) apply_subgoal(*subgoals, event);
    }
    std::vector<EventListener> server_listeners;
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(mu);
        for (const auto& [id, listener] : listeners) server_listeners.push_back(listener);
        if (event.session_id) {
            auto found = sessions.find(*event.session_id);
            if (found != sessions.end()) session = found->second;
        }
    }
    for (const auto& listener : server_listeners) listener(event);
    if (!session) return;
    std::vector<EventListener> session_listeners;
    {
        std::lock_guard lock(session->listener_mu);
        for (const auto& [id, listener] : session->listeners) session_listeners.push_back(listener);
    }
    for (const auto& listener : session_listeners) listener(event);
}

void AgentServer::State::stop_session(const std::string& session_id) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(mu);
        auto found = sessions.find(session_id);
        if (found != sessions.end()) {
            session = found->second;
            sessions.erase(found);
        }
    }
    if (!session) {
        wait_for_requests(session_id);
        return;
    }
    if (inline_platform) inline_platform->prepare_stop(session_id);
    session->gate->reset();
    if (inline_platform) {
        inline_platform->stop_session(session_id);
    } else if (connection) {
        try {
            const auto stopped = connection->begin_wait(session_id, "stop");
            connection->send(Json{{"type", "stop_session"}, {"sessionId", session_id}});
            connection->wait(stopped);
        } catch (...) {
            connection->cancel_wait(session_id, "stop");
        }
    }
    session->server->close();
    wait_for_requests(session_id);
    std::shared_ptr<SessionMemory> store;
    {
        std::lock_guard lock(mu);
        store = memory;
    }
    if (store) store->forget(session_id);
}

void AgentServer::State::end_session(const std::string& session_id, const std::string& raw_error) {
    const std::string message = raw_error.empty() ? "The platform ended this session"
                                                  : "The platform ended this session: " + raw_error;
    const auto error = std::make_exception_ptr(SessionEndedError(message));
    const auto session = take_session(session_id, error);
    if (!session) return;
    log_line(logger, "warn", session->name + ": " + message);
    AgentEvent event;
    event.type = "sessionEnded";
    event.session_id = session_id;
    event.error = raw_error;
    std::vector<EventListener> server_listeners;
    {
        std::lock_guard lock(mu);
        for (const auto& [id, listener] : listeners) server_listeners.push_back(listener);
    }
    for (const auto& listener : server_listeners) listener(event);
    std::vector<EventListener> session_listeners;
    {
        std::lock_guard lock(session->listener_mu);
        for (const auto& [id, listener] : session->listeners) session_listeners.push_back(listener);
    }
    for (const auto& listener : session_listeners) listener(event);
    drop_session(session, error);
}

/// Reconnecting stopped for good, so no session on this connection can go on.
void AgentServer::State::lose_connection(const std::string& reason) {
    const auto error = std::make_exception_ptr(ConnectionLostError("Connection to the platform was lost: " + reason));
    for (const auto& [session_id, token] : resumable()) {
        if (const auto session = take_session(session_id, error)) drop_session(session, error);
    }
    AgentEvent event;
    event.type = "connectionLost";
    event.error = reason;
    emit(event);
}

/// Remove a session that ended on its own. Every later turn() throws `error`. Null when it was already gone.
std::shared_ptr<AgentServer::State::Session> AgentServer::State::take_session(const std::string& session_id,
                                                                              std::exception_ptr error) {
    std::lock_guard lock(mu);
    auto found = sessions.find(session_id);
    if (found == sessions.end()) return nullptr;
    auto session = found->second;
    sessions.erase(found);
    ended[session_id] = std::move(error);
    return session;
}

std::shared_ptr<AgentServer::State::Session> AgentServer::State::session_for_turn(const std::string& session_id) {
    std::lock_guard lock(mu);
    auto found = sessions.find(session_id);
    if (found != sessions.end()) return found->second;
    auto gone = ended.find(session_id);
    if (gone != ended.end()) std::rethrow_exception(gone->second);
    throw std::runtime_error("Unknown session " + session_id);
}

/// Wait until every request_turn() callback was delivered, except one that is running on this thread.
/// An empty id waits for every session.
void AgentServer::State::wait_for_requests(const std::string& session_id) {
    std::unique_lock lock(requests_mu);
    requests_cv.wait(lock, [&] {
        return std::none_of(requests.begin(), requests.end(), [&](const auto& request) {
            return (session_id.empty() || request->session_id == session_id) &&
                   request->thread != std::this_thread::get_id();
        });
    });
}

/// Fail the turn in flight and free what the session held.
void AgentServer::State::drop_session(const std::shared_ptr<Session>& session, std::exception_ptr error) {
    session->gate->end(std::move(error));
    try {
        session->server->close();
    } catch (...) {
    }
    std::shared_ptr<SessionMemory> store;
    {
        std::lock_guard lock(mu);
        store = memory;
    }
    if (store) store->forget(session->id);
}

std::shared_ptr<SessionMemory> AgentServer::State::action_memory() {
    if (!memory_enabled) return nullptr;
    std::lock_guard lock(mu);
    if (!memory) {
        const std::string path = memory_path ? *memory_path : default_memory_path();
        memory = std::make_shared<SessionMemory>(path);
    }
    return memory;
}

void AgentServer::State::on_envelope(const Json& envelope) {
    const std::string type = envelope.value("type", "");
    const std::string session_id = envelope.value("sessionId", "");
    std::shared_ptr<Session> session;
    if (!session_id.empty()) {
        std::lock_guard lock(mu);
        auto found = sessions.find(session_id);
        if (found != sessions.end()) session = found->second;
    }
    if (type == "mcp") {
        if (session && session->mux && envelope.contains("message")) session->mux->receive(envelope.at("message"));
        return;
    }
    if (type == "turn_result") {
        if (session) session->gate->complete_turn(turn_report_from_wire(envelope));
        return;
    }
    if (type == "session_started") {
        if (session && envelope.contains("relationships") && envelope.at("relationships").is_array()) {
            for (const auto& item : envelope.at("relationships")) {
                if (!item.is_object()) continue;
                remember_relationship(session->relationships, relationship_from_ack(item));
            }
        }
        return;
    }
    if (type == "session_stopped") {
        std::string raw;
        if (envelope.contains("error") && envelope.at("error").is_string()) raw = envelope.at("error").get<std::string>();
        end_session(session_id, raw);
        return;
    }
    if (type == "session_event") {
        const std::string name = envelope.value("event", "");
        if ((name == "memory" || name == "relationship") && event_has_error(envelope)) return;
        AgentEvent event = event_from_wire(envelope);
        if (event.type == "relationship" && session) {
            Relationship relationship;
            relationship.about = event.about.value_or("");
            relationship.affinity = event.affinity.value_or(0);
            relationship.label = event.label.value_or("stranger");
            relationship.note = event.because.value_or("");
            remember_relationship(session->relationships, std::move(relationship));
        }
        emit(event);
        return;
    }
    if (type == "error") log_line(logger, "error", envelope.value("message", ""));
}

std::vector<std::pair<std::string, std::string>> AgentServer::State::resumable() {
    std::lock_guard lock(mu);
    std::vector<std::pair<std::string, std::string>> open;
    open.reserve(sessions.size());
    for (const auto& [id, session] : sessions) open.emplace_back(session->id, session->token);
    return open;
}

AgentServer::AgentServer(AgentServerOptions options) {
    std::optional<std::string> key = options.platform_key;
    if (!key) {
        if (const char* env = std::getenv("WSI_PLATFORM_KEY")) key = std::string(env);
    }
    if (key && key->empty()) key.reset();
    if (!options.inline_platform && !key) {
        throw std::runtime_error("Set WSI_PLATFORM_KEY or pass platform_key, unless an inline platform is provided");
    }
    state_ = std::make_shared<State>();
    state_->key = key.value_or("inline");
    state_->url = options.platform_url && !options.platform_url->empty() ? *options.platform_url : std::string(kPlatformUrl);
    state_->instructions = std::move(options.instructions);
    state_->turn_timeout_ms = options.turn_timeout_ms;
    state_->invoke_on = std::move(options.invoke_on);
    state_->logger = std::move(options.logger);
    state_->memory_enabled = options.memory;
    state_->memory_path = std::move(options.memory_path);
    state_->inline_platform = std::move(options.inline_platform);
    if (options.on_event) state_->listeners.emplace_back(state_->next_listener++, std::move(options.on_event));
}

AgentServer::~AgentServer() {
    try {
        close();
    } catch (...) {
    }
}

AgentServer::AgentServer(AgentServer&& other) noexcept : state_(std::move(other.state_)) {}

AgentServer& AgentServer::operator=(AgentServer&& other) noexcept {
    if (this != &other) {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}

AgentHandle AgentServer::start(Player& player, const StartOptions& options) {
    if (!state_) throw std::runtime_error("AgentServer is closed");
    if (options.max_actions && (*options.max_actions < 1 || *options.max_actions > 4)) {
        throw std::runtime_error("maxActions must be from 1 to 4");
    }
    const std::string player_id = require_player_id(options.player_id, state_->inline_platform == nullptr);
    state_->ensure_connected();
    ReflectedPlayer reflected = player.reflect();
    const std::string session_id = uuid_v4();
    const std::string session_token = uuid_v4();
    auto gate = std::make_shared<TurnGate>();
    std::string player_name = options.name.value_or(player.type_name());
    if (player_name.empty()) player_name = "player";
    std::shared_ptr<detail::SessionActionLog> actions;
    if (!options.memory) {
        if (auto memory = state_->action_memory()) {
            actions = std::make_shared<detail::SessionActionLog>(std::move(memory), session_id, player_name);
        }
    }
    const Json tools = reflected.tools;
    const Executor invoke_on = options.invoke_on ? options.invoke_on : state_->invoke_on;
    auto server = std::make_shared<detail::SessionMcpServer>(std::move(reflected), gate, "agent-player:" + player_name,
                                                            std::move(actions), invoke_on);
    auto session = std::make_shared<State::Session>();
    session->id = session_id;
    session->token = session_token;
    session->name = player_name;
    session->gate = gate;
    session->server = server;
    session->platform_memory = options.memory;
    session->relationships = std::make_shared<RelationshipBook>();
    session->subgoals = std::make_shared<SubgoalList>();
    const std::string prompt = join_instructions(state_->instructions, options.instructions, options.own_instructions);

    if (state_->inline_platform) {
        auto [server_transport, client_transport] = detail::InMemoryTransport::create_linked_pair();
        server->connect(server_transport);
        {
            std::lock_guard lock(state_->mu);
            state_->sessions.emplace(session_id, session);
        }
        StartSession request;
        request.session_id = session_id;
        request.session_token = session_token;
        request.name = player_name;
        request.tools = tools;
        request.instructions = prompt;
        if (options.goal && !options.goal->empty()) request.goal = options.goal;
        request.player_id = player_id;
        request.on_turn_result = [gate](const TurnReport& report) { gate->complete_turn(report); };
        request.on_event = [state = state_](const AgentEvent& event) { state->emit(event); };
        request.on_usage = {};
        request.logger = state_->logger;
        request.transport = client_transport;
        request.max_actions = options.max_actions;
        request.subgoals = options.subgoals;
        try {
            state_->inline_platform->start_session(request);
        } catch (...) {
            state_->stop_session(session_id);
            throw;
        }
    } else {
        if (!state_->connection) throw std::runtime_error("Not connected");
        auto mux = state_->connection->create_transport(session_id);
        server->connect(mux);
        session->mux = mux;
        {
            std::lock_guard lock(state_->mu);
            state_->sessions.emplace(session_id, session);
        }
        try {
            const auto started = state_->connection->begin_wait(session_id, "start");
            Json body = Json{{"type", "start_session"}, {"sessionId", session_id}, {"sessionToken", session_token},
                             {"name", player_name},     {"tools", tools},           {"instructions", prompt},
                             {"playerId", player_id}};
            if (options.goal && !options.goal->empty()) body["goal"] = *options.goal;
            if (options.memory) body["memory"] = true;
            if (options.max_actions) body["maxActions"] = *options.max_actions;
            if (!options.subgoals) body["subgoals"] = false;
            state_->connection->send(body);
            state_->connection->wait(started);
        } catch (...) {
            state_->stop_session(session_id);
            throw;
        }
    }

    AgentHandle handle;
    handle.session_id_ = session_id;
    handle.state_ = std::make_shared<AgentHandle::Access>();
    handle.state_->server = state_;
    handle.state_->session_id = session_id;
    handle.state_->platform_memory = options.memory;
    handle.state_->relationships = session->relationships;
    handle.state_->subgoals = session->subgoals;
    handle.state_->invoke_on = invoke_on;
    return handle;
}

Subscription AgentServer::on(EventListener listener) {
    if (!state_) return Subscription{};
    int id = 0;
    {
        std::lock_guard lock(state_->mu);
        id = state_->next_listener++;
        state_->listeners.emplace_back(id, std::move(listener));
    }
    std::weak_ptr<State> weak = state_;
    return Subscription([weak, id] {
        auto state = weak.lock();
        if (!state) return;
        std::lock_guard lock(state->mu);
        std::erase_if(state->listeners, [&](const auto& item) { return item.first == id; });
    });
}

void AgentServer::interrupt() {
    if (!state_) return;
    std::shared_ptr<PlatformConnection> connection;
    {
        std::lock_guard lock(state_->mu);
        connection = state_->connection;
    }
    if (connection) connection->close();
}

void AgentServer::close() {
    auto state = state_;
    if (!state) return;
    {
        std::lock_guard lock(state->mu);
        if (state->closing) return;
        state->closing = true;
    }
    try {
        std::vector<std::string> ids;
        {
            std::lock_guard lock(state->mu);
            for (const auto& [id, session] : state->sessions) ids.push_back(id);
        }
        for (const auto& id : ids) state->stop_session(id);
        state->wait_for_requests();
        if (state->inline_platform) {
            try {
                state->inline_platform->close();
            } catch (...) {
            }
        }
        if (state->connection) {
            state->connection->close();
            state->connection.reset();
        }
        if (state->memory) {
            state->memory->close();
            state->memory.reset();
        }
        {
            std::lock_guard connecting(state->connect_mu);
            state->started = false;
        }
    } catch (...) {
        std::lock_guard lock(state->mu);
        state->closing = false;
        throw;
    }
    std::lock_guard lock(state->mu);
    state->closing = false;
}

const std::string& AgentHandle::session_id() const { return session_id_; }

namespace {

TurnResult turn_result(const TurnReport& report) {
    if (!report.ok) {
        if (report.connection_lost) {
            throw ConnectionLostError(report.error.value_or("Connection to the platform was lost"));
        }
        throw TurnFailedError(report.error.value_or("turn failed"), report.attempt_details);
    }
    TurnResult result;
    result.action = report.action.value_or("unknown");
    result.args = report.args.value_or(Json::object());
    result.result = report.result.value_or(Json(nullptr));
    result.attempts = report.attempts == 0 ? 1 : report.attempts;
    result.usage = report.usage.value_or(TokenUsage{});
    result.steps = report.steps;
    return result;
}

}  // namespace

TurnResult AgentHandle::turn(const TurnOptions& options) {
    auto server = state_ ? state_->server.lock() : nullptr;
    if (!server) throw std::runtime_error("Unknown session " + session_id_);
    const auto session = server->session_for_turn(session_id_);
    const int timeout = options.timeout_ms.value_or(server->turn_timeout_ms.value_or(kDefaultTurnTimeoutMs));
    return turn_result(session->gate->run_turn(timeout, options.signal));
}

void AgentHandle::request_turn(std::function<void(const TurnOutcome&)> done, const TurnOptions& options) {
    using Session = AgentServer::State::Session;
    auto server = state_ ? state_->server.lock() : nullptr;
    std::shared_ptr<Session> session;
    std::exception_ptr refused;
    try {
        if (!server) throw std::runtime_error("Unknown session " + session_id_);
        session = server->session_for_turn(session_id_);
        // Begin here, so is_busy() is true as soon as this returns.
        session->gate->begin_turn(options.signal);
    } catch (...) {
        refused = std::current_exception();
    }
    const int timeout =
        options.timeout_ms.value_or(server ? server->turn_timeout_ms.value_or(kDefaultTurnTimeoutMs) : 0);
    auto request = std::make_shared<AgentServer::State::Request>();
    request->session_id = session_id_;
    if (server) {
        std::lock_guard lock(server->requests_mu);
        server->requests.push_back(request);
    }
    std::thread([server, session, request, refused, timeout, signal = options.signal, done = std::move(done),
                 invoke_on = state_ ? state_->invoke_on : Executor{}] {
        if (server) {
            std::lock_guard lock(server->requests_mu);
            request->thread = std::this_thread::get_id();
        }
        TurnOutcome outcome;
        outcome.error = refused;
        if (!refused) {
            try {
                outcome.result = turn_result(session->gate->await_turn(timeout, signal));
            } catch (...) {
                outcome.error = std::current_exception();
            }
        }
        try {
            if (invoke_on) {
                invoke_on([done, outcome] { done(outcome); });
            } else {
                done(outcome);
            }
        } catch (...) {
            // The callback belongs to the game. There is nobody here to hand its error to.
        }
        if (!server) return;
        std::lock_guard lock(server->requests_mu);
        std::erase(server->requests, request);
        server->requests_cv.notify_all();
    }).detach();
}

bool AgentHandle::is_busy() const {
    auto server = state_ ? state_->server.lock() : nullptr;
    if (!server) return false;
    std::shared_ptr<AgentServer::State::Session> session;
    {
        std::lock_guard lock(server->mu);
        auto found = server->sessions.find(session_id_);
        if (found == server->sessions.end()) return false;
        session = found->second;
    }
    return session->gate->busy();
}

std::vector<Subgoal> AgentHandle::subgoals() const {
    auto server = state_ ? state_->server.lock() : nullptr;
    if (!server) return {};
    {
        std::lock_guard lock(server->mu);
        if (server->sessions.find(session_id_) == server->sessions.end()) return {};
    }
    std::lock_guard lock(state_->subgoals->mu);
    return state_->subgoals->items;
}

void AgentHandle::observe(const std::string& text, const std::string& about) {
    if (!state_ || text.empty() || !state_->platform_memory) return;
    auto server = state_->server.lock();
    if (!server) return;
    std::shared_ptr<PlatformConnection> connection;
    {
        std::lock_guard lock(server->mu);
        if (server->sessions.find(session_id_) == server->sessions.end()) return;
        connection = server->connection;
    }
    if (!connection) return;
    try {
        Json body = Json{{"type", "observe"}, {"sessionId", session_id_}, {"text", text}};
        if (!about.empty()) body["about"] = about;
        connection->send(body);
    } catch (...) {
    }
}

std::map<std::string, Relationship> AgentHandle::relationships() const {
    if (!state_ || !state_->relationships) return {};
    std::lock_guard lock(state_->relationships->mu);
    return state_->relationships->entries;
}

void AgentHandle::stop() {
    if (!state_) return;
    auto server = state_->server.lock();
    if (!server) return;
    server->stop_session(session_id_);
}

Subscription AgentHandle::on(EventListener listener) {
    if (!state_) return Subscription{};
    auto server = state_->server.lock();
    if (!server) return Subscription{};
    std::shared_ptr<AgentServer::State::Session> session;
    {
        std::lock_guard lock(server->mu);
        auto found = server->sessions.find(session_id_);
        if (found == server->sessions.end()) return Subscription{};
        session = found->second;
    }
    int id = 0;
    {
        std::lock_guard lock(session->listener_mu);
        id = session->next_listener++;
        session->listeners.emplace_back(id, std::move(listener));
    }
    std::weak_ptr<AgentServer::State::Session> weak = session;
    return Subscription([weak, id] {
        auto current = weak.lock();
        if (!current) return;
        std::lock_guard lock(current->listener_mu);
        std::erase_if(current->listeners, [&](const auto& item) { return item.first == id; });
    });
}

}  // namespace wsi
