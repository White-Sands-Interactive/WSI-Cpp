#pragma once

#include "wsi/event.hpp"
#include "wsi/logger.hpp"
#include "wsi/player.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace wsi {

namespace detail {
class MessageTransport;
}

class AbortSignal;

/// Runs a task on a thread the game chooses, for example by queueing it for the next frame.
using Executor = std::function<void(std::function<void()> task)>;

struct TurnOptions {
    /// Overrides the server default. turn() throws TurnTimeoutError when exceeded.
    std::optional<int> timeout_ms{};
    /// Abort the wait for the platform's turn result. nullptr means no signal.
    AbortSignal* signal = nullptr;
};

struct StartOptions {
    /// Label stored with the session. Defaults to the player type name.
    std::optional<std::string> name{};
    /// Added to the model prompt for this player only.
    std::optional<std::string> goal{};
    /// Extra instructions appended to the default agent prompt.
    std::optional<std::string> instructions{};
    /// Send only `instructions`. The default prompt and the server prompt are left out.
    bool own_instructions = false;
    /// Ask the platform to keep this character's memory and relationships.
    /// The local `done` list is left out of the view. This is not AgentServerOptions::memory.
    bool memory = false;
    /// How many game actions one turn may play, from 1 to 4. Omit it and the platform plays one.
    /// Anything else throws before connecting.
    std::optional<int> max_actions{};
    /// False tells the platform to drop its subgoal tools. The platform owns those tools.
    bool subgoals = true;
    /// Character ID from the Players page. Required when connecting to the platform.
    /// One platform key covers every character in the game; this field chooses which one plays.
    std::optional<std::string> player_id{};
    /// Used for this player in place of AgentServerOptions::invoke_on.
    Executor invoke_on{};
};

/// What an inline platform receives for one player.
struct StartSession {
    std::string session_id;
    std::string session_token;
    std::string name;
    Json tools = Json::array();
    std::string instructions;
    std::optional<std::string> goal{};
    /// Character ID, when the caller supplied one. The offline loop does not read it.
    std::string player_id;
    std::function<void(const TurnReport&)> on_turn_result;
    std::function<void(const AgentEvent&)> on_event;
    std::function<void(int tokens)> on_usage;
    Logger logger{};
    /// Linked to this session's tool server. The testing loop reads it. Game code leaves it alone.
    std::shared_ptr<detail::MessageTransport> transport{};
    /// How many game actions one turn may play. Empty means one.
    std::optional<int> max_actions{};
    /// False takes the subgoal tools away.
    bool subgoals = true;
};

/// In-process platform used by testing::create_test_platform and local runs.
class InlinePlatform {
 public:
    virtual ~InlinePlatform() = default;
    virtual void start_session(const StartSession& session) = 0;
    /// Mark the session stopped before its wait is released, so the loop does not take another action.
    virtual void prepare_stop(const std::string& session_id) { (void)session_id; }
    virtual void stop_session(const std::string& session_id) = 0;
    virtual void close() {}
};

struct AgentServerOptions {
    /// Platform key for the game. Every session on this connection uses it.
    /// Defaults to the WSI_PLATFORM_KEY environment variable.
    /// Not required when inline_platform is set.
    /// The character is selected per session with StartOptions::player_id.
    std::optional<std::string> platform_key{};
    /// Skip the outbound WebSocket and run against this in-process platform.
    std::shared_ptr<InlinePlatform> inline_platform{};
    /// Replaces the default agent instructions for every character on this server.
    std::optional<std::string> instructions{};
    /// Default timeout for turn(). Default: 60 seconds.
    std::optional<int> turn_timeout_ms{};
    /// Receives connection and session events for every player on this server.
    EventListener on_event{};
    /// Where the SDK writes warnings. Nothing is written when the functions are empty.
    Logger logger{};
    /// Turn the action log off. The view then has no done field.
    bool memory = true;
    /// SQLite file of actions each character has already called.
    /// Defaults to .wsi/agent-memory.sqlite in the current directory.
    std::optional<std::string> memory_path{};
    /// WebSocket URL of the platform. Leave it empty to connect to kPlatformUrl.
    std::optional<std::string> platform_url{};
    /// Runs see(), the player's actions, and request_turn() callbacks. Set it when they touch objects that
    /// belong to one thread. Leave it empty and they run on the SDK's threads.
    /// The thread that runs these tasks must not block on turn(): use request_turn() there.
    Executor invoke_on{};
};

/// Cancel a turn() wait. abort() unblocks the wait with reason.
class AbortSignal {
 public:
    AbortSignal();
    ~AbortSignal();

    AbortSignal(const AbortSignal&) = delete;
    AbortSignal& operator=(const AbortSignal&) = delete;

    void abort(const std::string& reason = {});
    bool aborted() const;
    /// Message thrown from turn() after abort(). Empty when not aborted.
    std::string reason() const;
    /// Fires when abort() is called. The subscription removes the listener.
    Subscription on_abort(std::function<void()> listener);

 private:
    struct State;
    std::shared_ptr<State> state_;
};

/// One started player. turn() grants that character one chance to act.
class AgentHandle {
 public:
    AgentHandle() = default;

    const std::string& session_id() const;

    /// Grant this session one turn.
    /// Returns what the agent did, or throws after a second failed action, a timeout, a lost connection,
    /// or SessionEndedError when the platform has ended the session.
    TurnResult turn(const TurnOptions& options = {});

    /// Grant this session one turn without blocking. `done` is called exactly once, through
    /// AgentServerOptions::invoke_on when it is set, otherwise on an SDK thread.
    /// Once stop() returns, `done` has been called or handed to invoke_on. options.signal must outlive the turn.
    void request_turn(std::function<void(const TurnOutcome&)> done, const TurnOptions& options = {});

    /// True while a turn is being played.
    bool is_busy() const;

    /// The subgoals the model is working on in this session.
    std::vector<Subgoal> subgoals() const;

    /// Stop the remote agent for this session. The AgentServer stays up.
    void stop();

    /// Tell the character about something that happened, without starting a turn.
    /// Kept on the platform. Needs StartOptions::memory. Does nothing on an inline server.
    void observe(const std::string& text, const std::string& about = {});

    /// How the character feels about each person it knows, keyed by lower-case name.
    /// The last copy remains after the platform ends the session.
    std::map<std::string, Relationship> relationships() const;

    /// Subscribe to this session's action, retry, and failure events.
    Subscription on(EventListener listener);

    explicit operator bool() const { return static_cast<bool>(state_); }

 private:
    struct Access;
    friend class AgentServer;
    std::shared_ptr<Access> state_;
    std::string session_id_;
};

/// One in-process tool server and one outbound connection to the platform.
/// Every start() is its own session. The game calls turn() to decide whose turn it is.
class AgentServer {
    friend class AgentHandle;

 public:
    explicit AgentServer(AgentServerOptions options = {});
    ~AgentServer();

    AgentServer(const AgentServer&) = delete;
    AgentServer& operator=(const AgentServer&) = delete;
    AgentServer(AgentServer&&) noexcept;
    AgentServer& operator=(AgentServer&&) noexcept;

    /// Reflect the player into tools, register a session, and return a handle.
    /// The player must outlive the session.
    AgentHandle start(Player& player, const StartOptions& options = {});

    /// Subscribe to every session, plus connection events.
    Subscription on(EventListener listener);

    /// Stop every session and close the platform connection.
    void close();

    /// Close the platform socket from any thread, for good. A start() that is waiting throws.
    /// A turn() that is waiting keeps waiting, and sessions stay until close().
    void interrupt();

 private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace wsi
