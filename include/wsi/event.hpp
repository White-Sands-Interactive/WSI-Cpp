#pragma once

#include "wsi/error.hpp"
#include "wsi/json.hpp"

#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wsi {

/// How the character feels about one person. `affinity` runs from -100 to 100.
struct Relationship {
    std::string about;
    int affinity = 0;
    std::string label;
    std::optional<std::string> note;
};

/// One active subgoal the model set for this session. `progress` holds its newest notes, oldest first.
struct Subgoal {
    std::string id;
    std::string objective;
    std::vector<std::string> progress;
};

/// One game action inside a turn that played more than one. Subgoal calls are not steps.
struct Step {
    std::string action;
    Json args = Json::object();
    std::optional<Json> result;
    std::optional<std::string> error;
};

/// One action, subgoal change, retry, failure, memory change, or connection change.
/// `disconnected`, `reconnected`, and `connectionLost` have no session id.
/// `type` is `action`, `subgoal`, `retry`, `turnFailed`, `memory`, `relationship`,
/// `sessionEnded`, `disconnected`, `reconnected`, or `connectionLost`.
/// `connectionLost` means the SDK stopped trying to reconnect. Every session has ended, and `error` says why.
/// A `subgoal` event's `args` carries `id` when the platform assigned or received one.
struct AgentEvent {
    std::string type;
    std::optional<std::string> session_id;
    std::optional<std::string> action;
    std::optional<Json> args;
    std::optional<std::string> error;
    std::optional<std::string> about;
    std::optional<std::string> note;
    std::optional<int> affinity;
    std::optional<std::string> label;
    std::optional<int> change;
    std::optional<std::string> because;
};

using EventListener = std::function<void(const AgentEvent&)>;

/// Unsubscribes when destroyed.
class Subscription {
 public:
    Subscription() = default;
    explicit Subscription(std::function<void()> unsubscribe) : unsubscribe_(std::move(unsubscribe)) {}

    ~Subscription() { reset(); }

    Subscription(Subscription&& other) noexcept : unsubscribe_(std::move(other.unsubscribe_)) {}

    Subscription& operator=(Subscription&& other) noexcept {
        if (this != &other) {
            reset();
            unsubscribe_ = std::move(other.unsubscribe_);
        }
        return *this;
    }

    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;

    void reset() {
        if (unsubscribe_) {
            auto fn = std::move(unsubscribe_);
            unsubscribe_ = nullptr;
            fn();
        }
    }

 private:
    std::function<void()> unsubscribe_;
};

struct TokenUsage {
    int prompt_tokens = 0;
    int completion_tokens = 0;
};

/// What the agent did on one granted turn.
struct TurnResult {
    std::string action;
    Json args = Json::object();
    Json result = nullptr;
    int attempts = 1;
    TokenUsage usage;
    /// Every game action played, when the platform sends `steps`. Absent when it does not.
    std::optional<std::vector<Step>> steps;
};

/// What AgentHandle::request_turn hands to its callback: a result, or the error turn() would have thrown.
struct TurnOutcome {
    std::optional<TurnResult> result;
    std::exception_ptr error;

    bool ok() const { return result.has_value(); }

    /// The result. Rethrows the error when there is none.
    const TurnResult& get() const {
        if (error) std::rethrow_exception(error);
        return *result;
    }
};

/// Outcome of one turn. The platform sends this as `turn_result`.
struct TurnReport {
    bool ok = false;
    std::optional<std::string> error;
    std::optional<std::string> action;
    std::optional<Json> args;
    std::optional<Json> result;
    int attempts = 0;
    std::vector<Attempt> attempt_details;
    std::optional<TokenUsage> usage;
    bool connection_lost = false;
    std::optional<std::vector<Step>> steps;
};

}  // namespace wsi
