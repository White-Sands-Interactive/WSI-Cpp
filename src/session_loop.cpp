#include "session_loop.hpp"

#include "log.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace wsi {
namespace {

std::string tool_error_message(const detail::ToolPayload& result) {
    if (result.json.is_object() && result.json.contains("error")) {
        const auto& error = result.json.at("error");
        if (error.is_string()) return error.get<std::string>();
        return error.dump();
    }
    return result.text;
}

constexpr int kMaxActiveSubgoals = 8;
constexpr int kMaxSubgoalRunes = 240;
constexpr int kMaxProgressNotes = 5;
constexpr int kMaxSubgoalCallsPerTurn = 4;

constexpr const char* kSubgoalInstructions =
    "Subgoals last until you complete them, and only while this session is alive. The session goal stays for the "
    "whole session. Call add_subgoal to add one, update_subgoal to record progress, and complete_subgoal to retire "
    "it. Those calls are not a game move. After them, call exactly one game action.";

bool is_subgoal_tool(const std::string& name) {
    return name == "add_subgoal" || name == "update_subgoal" || name == "complete_subgoal";
}

bool is_state_tool(const std::string& name) { return name == "wait" || name == "see"; }

std::size_t utf8_length(const std::string& text) {
    std::size_t count = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

std::string trim_copy(std::string text) {
    const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
    text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(), text.end());
    return text;
}

std::string arg_string(const Json& args, const std::string& key) {
    if (!args.is_object() || !args.contains(key) || args.at(key).is_null()) return "";
    const Json& value = args.at(key);
    if (value.is_string()) return trim_copy(value.get<std::string>());
    if (value.is_number()) {
        const double number = value.get<double>();
        if (number >= 0 && number < 1e15 && number == std::trunc(number)) {
            return std::to_string(static_cast<long long>(number));
        }
    }
    return "";
}

}  // namespace

/// One session's active subgoals, as the platform keeps them. Limits and texts match the hosted loop.
struct SubgoalBoard {
    std::vector<Subgoal> items;
    int next = 0;
    int calls = 0;

    void begin_turn() { calls = 0; }
    bool open() const { return calls < kMaxSubgoalCallsPerTurn; }

    std::string list_text() const {
        if (items.empty()) return "Active subgoals: none.";
        std::string text = "Active subgoals:";
        for (const auto& item : items) {
            text += "\n" + item.id + ". " + item.objective;
            text += "\n   progress: ";
            if (item.progress.empty()) {
                text += "none";
            } else {
                for (std::size_t i = 0; i < item.progress.size(); ++i) {
                    if (i != 0) text += "; ";
                    text += item.progress[i];
                }
            }
        }
        return text;
    }

    /// A call past the per-turn cap is refused and does not change the board.
    /// Other rejections still count toward the cap. The string result is the
    /// model-facing text, the id, and the error. An empty error means success.
    std::tuple<std::string, std::string, std::string> apply(const std::string& name, const Json& args) {
        if (!open()) return {"", "", "subgoal tools are closed for this turn"};
        ++calls;
        if (name == "add_subgoal") return add(arg_string(args, "objective"));
        if (name == "update_subgoal") return update(arg_string(args, "id"), arg_string(args, "progress"));
        if (name == "complete_subgoal") return complete(arg_string(args, "id"));
        return {"", "", "unknown subgoal tool " + name};
    }

    std::tuple<std::string, std::string, std::string> add(const std::string& raw) {
        const std::string objective = trim_copy(raw);
        if (objective.empty()) return {"", "", "objective is required"};
        if (utf8_length(objective) > static_cast<std::size_t>(kMaxSubgoalRunes)) {
            return {"", "", "objective must be " + std::to_string(kMaxSubgoalRunes) + " characters or less"};
        }
        if (static_cast<int>(items.size()) >= kMaxActiveSubgoals) {
            return {"", "", std::to_string(kMaxActiveSubgoals) +
                                " active subgoals is the maximum. Complete one before adding another."};
        }
        ++next;
        const std::string id = std::to_string(next);
        items.push_back(Subgoal{id, objective, {}});
        return {"Added subgoal " + id + ": " + objective + ".", id, ""};
    }

    std::tuple<std::string, std::string, std::string> update(const std::string& id, const std::string& raw) {
        if (id.empty()) return {"", "", "id is required"};
        const std::string progress = trim_copy(raw);
        if (progress.empty()) return {"", id, "progress is required"};
        if (utf8_length(progress) > static_cast<std::size_t>(kMaxSubgoalRunes)) {
            return {"", id, "progress must be " + std::to_string(kMaxSubgoalRunes) + " characters or less"};
        }
        Subgoal* item = find(id);
        if (item == nullptr) return {"", id, "no active subgoal with id " + id};
        item->progress.push_back(progress);
        if (static_cast<int>(item->progress.size()) > kMaxProgressNotes) {
            item->progress.erase(item->progress.begin(), item->progress.end() - kMaxProgressNotes);
        }
        return {"Updated subgoal " + id + ".", id, ""};
    }

    std::tuple<std::string, std::string, std::string> complete(const std::string& id) {
        if (id.empty()) return {"", "", "id is required"};
        for (auto it = items.begin(); it != items.end(); ++it) {
            if (it->id != id) continue;
            const std::string objective = it->objective;
            items.erase(it);
            return {"Completed subgoal " + id + " (" + objective + "). It is no longer active.", id, ""};
        }
        return {"", id, "no active subgoal with id " + id};
    }

    Subgoal* find(const std::string& id) {
        for (auto& item : items) {
            if (item.id == id) return &item;
        }
        return nullptr;
    }
};

namespace {

/// The active ids are listed, so a model can only pick a real one.
Json subgoal_tools(const std::vector<Subgoal>& active) {
    Json id{{"type", "string"}};
    for (const auto& subgoal : active) id["enum"].push_back(subgoal.id);
    return Json::array({
        Json{{"name", "add_subgoal"},
             {"description", "Add a subgoal for this session. It stays until you complete it. This is not a game move."},
             {"inputSchema",
              Json{{"type", "object"},
                   {"properties", Json{{"objective", Json{{"type", "string"}, {"description", "What this subgoal is, in one sentence."}}}}},
                   {"required", Json::array({"objective"})},
                   {"additionalProperties", false}}}},
        Json{{"name", "update_subgoal"},
             {"description", "Record progress on an active subgoal. This is not a game move."},
             {"inputSchema",
              Json{{"type", "object"},
                   {"properties",
                    Json{{"id", id},
                         {"progress", Json{{"type", "string"}, {"description", "What has happened toward this subgoal."}}}}},
                   {"required", Json::array({"id", "progress"})},
                   {"additionalProperties", false}}}},
        Json{{"name", "complete_subgoal"},
             {"description", "Complete an active subgoal and drop it. This is not a game move."},
             {"inputSchema",
              Json{{"type", "object"},
                   {"properties", Json{{"id", id}}},
                   {"required", Json::array({"id"})},
                   {"additionalProperties", false}}}},
    });
}

Json assistant_message(const testing::ToolCall& call) {
    return Json{{"role", "assistant"}, {"content", "Called " + call.name + "(" + call.arguments.dump() + ")"}};
}

TurnReport failed_turn(const std::string& error, std::vector<Attempt> attempts, const TokenUsage& usage) {
    TurnReport report;
    report.error = error;
    report.attempts = static_cast<int>(attempts.size());
    report.attempt_details = std::move(attempts);
    report.usage = usage;
    return report;
}

/// The model could not answer. This turn fails and the next one asks it again.
class ModelRequestError : public std::runtime_error {
 public:
    using std::runtime_error::runtime_error;
};

}  // namespace

AgentEvent loop_event_to_agent_event(const std::string& session_id, const Json& event) {
    const std::string name = event.value("event", "");
    AgentEvent out;
    out.session_id = session_id;
    if (name == "action") {
        out.type = "action";
        out.action = event.value("action", "unknown");
        out.args = event.contains("args") && event.at("args").is_object() ? event.at("args") : Json::object();
        return out;
    }
    if (name == "retry") {
        out.type = "retry";
        out.action = event.value("action", "unknown");
        out.args = event.contains("args") && event.at("args").is_object() ? event.at("args") : Json::object();
        out.error = event.value("error", "action failed");
        return out;
    }
    if (name == "subgoal") {
        out.type = "subgoal";
        out.action = event.value("action", "unknown");
        out.args = event.contains("args") && event.at("args").is_object() ? event.at("args") : Json::object();
        if (event.contains("error") && event.at("error").is_string() && !event.at("error").get<std::string>().empty()) {
            out.error = event.at("error").get<std::string>();
        }
        return out;
    }
    out.type = "turnFailed";
    out.error = event.value("error", "turn failed");
    if (event.contains("action") && event.at("action").is_string() && !event.at("action").get<std::string>().empty()) {
        out.action = event.at("action").get<std::string>();
    }
    if (event.contains("args") && event.at("args").is_object()) out.args = event.at("args");
    return out;
}

SessionLoop::SessionLoop(const StartSession& session, std::shared_ptr<testing::Model> model)
    : session_(session), model_(std::move(model)), board_(std::make_unique<SubgoalBoard>()) {}

SessionLoop::~SessionLoop() { stop(); }

void SessionLoop::start() {
    if (thread_.joinable()) return;
    client_.connect(session_.transport);
    thread_ = std::thread([this] {
        try {
            run();
        } catch (const std::exception& ex) {
            if (stopped_) return;
            log_line(session_.logger, "error", "session " + session_.session_id + " crashed: " + ex.what());
            if (session_.on_turn_result) session_.on_turn_result(failed_turn(ex.what(), {}, {}));
        } catch (...) {
        }
    });
}

void SessionLoop::request_stop() { stopped_ = true; }

void SessionLoop::stop() {
    stopped_ = true;
    try {
        client_.close();
    } catch (...) {
    }
    if (thread_.joinable()) thread_.join();
}

void SessionLoop::run() {
    Json action_tools = Json::array();
    for (const auto& tool : client_.list_tools()) {
        if (is_move(tool.value("name", ""))) action_tools.push_back(tool);
    }
    while (!stopped_) {
        const detail::ToolPayload view = client_.call_tool("wait", Json::object());
        if (stopped_) return;
        const TurnReport report = view.is_error ? failed_turn(view.text, {}, {}) : play_turn(action_tools, view.text);
        if (session_.on_turn_result) session_.on_turn_result(report);
    }
}

TurnReport SessionLoop::play_turn(const Json& action_tools, const std::string& view) {
    TokenUsage usage;
    std::vector<Attempt> attempts;
    board_->begin_turn();
    const std::string prompt =
        session_.subgoals
            ? "It is your turn. Current view:\n" + view + "\n\n" + board_->list_text() +
                  "\n\nYou may call add_subgoal, update_subgoal, or complete_subgoal. Those are not a move.\n"
                  "Otherwise call exactly one action tool."
            : "It is your turn. Current view:\n" + view + "\nCall exactly one action tool.";
    Json messages = Json::array({Json{{"role", "user"}, {"content", prompt}}});

    for (;;) {
        Json tools = action_tools;
        if (session_.subgoals && board_->open()) {
            for (const auto& tool : subgoal_tools(board_->items)) tools.push_back(tool);
        }
        std::vector<testing::ToolCall> moves;
        try {
            for (auto& call : decide(tools, messages, usage)) {
                if (session_.subgoals && is_subgoal_tool(call.name) && board_->open()) {
                    use_subgoal(call, messages);
                } else {
                    moves.push_back(std::move(call));
                }
            }
        } catch (const ModelRequestError& ex) {
            log_line(session_.logger, "warn", "session " + session_.session_id + ": " + ex.what());
            return failed_turn(ex.what(), std::move(attempts), usage);
        }
        if (moves.empty()) continue;

        const testing::ToolCall& first = moves.front();
        auto [error, result] = play(first);
        if (error.empty()) {
            TurnReport report;
            report.ok = true;
            report.action = first.name;
            report.args = first.arguments;
            report.result = result.json;
            report.attempts = static_cast<int>(attempts.size()) + 1;
            report.usage = usage;
            std::vector<Step> steps{Step{first.name, first.arguments, result.json, std::nullopt}};
            const std::size_t allowed =
                std::min(moves.size(), static_cast<std::size_t>(session_.max_actions.value_or(1)));
            // A later action that fails ends the turn. The ones before it stand.
            for (std::size_t i = 1; i < allowed; ++i) {
                const auto [step_error, step_result] = play(moves[i]);
                Step step{moves[i].name, moves[i].arguments, std::make_optional(step_result.json), std::nullopt};
                if (!step_error.empty()) step.error = step_error;
                steps.push_back(std::move(step));
                if (!step_error.empty()) break;
            }
            if (steps.size() > 1) report.steps = std::move(steps);
            return report;
        }

        if (!attempts.empty() && !is_move(first.name)) {
            const std::string message = "Retry returned " + first.name + " instead of an action (after: " +
                                        attempts.back().error + ")";
            emit(Json{{"event", "turnFailed"}, {"error", message}});
            return failed_turn(message, std::move(attempts), usage);
        }

        attempts.push_back(Attempt{first.name, first.arguments, error});
        if (attempts.size() >= 2) {
            log_line(session_.logger, "warn",
                     "session " + session_.session_id + " retry " + first.name + " failed: " + error);
            emit(Json{{"event", "turnFailed"}, {"action", first.name}, {"args", first.arguments}, {"error", error}});
            return failed_turn(error, std::move(attempts), usage);
        }

        log_line(session_.logger, "warn",
                 "session " + session_.session_id + " action " + first.name + " failed: " + error + "; retrying once");
        emit(Json{{"event", "retry"}, {"action", first.name}, {"args", first.arguments}, {"error", error}});
        messages.push_back(assistant_message(first));
        messages.push_back(Json{{"role", "tool"},
                                {"name", first.name},
                                {"content", result.text.empty() ? error : result.text},
                                {"isError", true}});
        messages.push_back(Json{{"role", "user"},
                                {"content", "Action " + first.name + " failed: " + error +
                                                "\nRetry once with a different legal action (or different arguments)."
                                                "\nDo not repeat the same failing call. Do not call wait or see."
                                                "\nCurrent view was:\n" +
                                                view}});
    }
}

/// wait and see are how the loop reads state, and subgoal calls are bookkeeping. Neither is a move.
bool SessionLoop::is_move(const std::string& name) const {
    return !is_state_tool(name) && !(session_.subgoals && is_subgoal_tool(name));
}

std::pair<std::string, detail::ToolPayload> SessionLoop::play(const testing::ToolCall& call) {
    if (is_state_tool(call.name)) return {call.name + " is not an action", {}};
    if (!is_move(call.name)) return {"subgoal tools are closed for this turn", {}};
    emit(Json{{"event", "action"}, {"action", call.name}, {"args", call.arguments}});
    auto result = client_.call_tool(call.name, call.arguments);
    std::string error;
    if (result.is_error) {
        error = tool_error_message(result);
        if (error.empty()) error = "action failed";
    }
    return {error, std::move(result)};
}

void SessionLoop::use_subgoal(const testing::ToolCall& call, Json& messages) {
    const auto [text, id, error] = board_->apply(call.name, call.arguments);
    Json args = call.arguments;
    if (!id.empty()) args["id"] = id;
    Json event{{"event", "subgoal"}, {"action", call.name}, {"args", args}};
    if (!error.empty()) event["error"] = error;
    log_line(session_.logger, "info",
             error.empty() ? "subgoal updated " + call.name + " id " + id
                           : "subgoal rejected " + call.name + ": " + error);
    emit(event);
    messages.push_back(assistant_message(call));
    messages.push_back(Json{{"role", "tool"},
                            {"name", call.name},
                            {"content", (error.empty() ? text : error) + "\n\n" + board_->list_text()},
                            {"isError", !error.empty()}});
    if (!board_->open()) {
        messages.push_back(Json{{"role", "user"},
                                {"content",
                                 "Subgoal tools are closed for this turn. Call exactly one game action. "
                                 "Do not call wait or see."}});
    }
}

std::string SessionLoop::instructions() const {
    std::string text = session_.instructions;
    const auto add = [&](const std::string& part) { text += (text.empty() ? "" : "\n\n") + part; };
    if (session_.goal && !session_.goal->empty()) add("Your goal: " + *session_.goal);
    if (session_.subgoals) add(kSubgoalInstructions);
    if (session_.max_actions.value_or(1) > 1) {
        add("You may call up to " + std::to_string(*session_.max_actions) +
            " action tools in one reply. They run in the order you call them, so you can speak and then act.");
    }
    return text;
}

std::vector<testing::ToolCall> SessionLoop::decide(const Json& tools, const Json& messages, TokenUsage& usage) {
    testing::ModelDecision decision;
    try {
        decision = model_->decide(instructions(), tools, messages);
    } catch (const std::exception& ex) {
        throw ModelRequestError(std::string("model request failed: ") + ex.what());
    } catch (...) {
        throw ModelRequestError("model request failed: unknown error");
    }
    usage.prompt_tokens += decision.usage.prompt_tokens;
    usage.completion_tokens += decision.usage.completion_tokens;
    if (session_.on_usage) session_.on_usage(decision.usage.prompt_tokens + decision.usage.completion_tokens);
    std::vector<testing::ToolCall> calls{std::move(decision.call)};
    for (auto& call : decision.more) calls.push_back(std::move(call));
    for (auto& call : calls) {
        if (!call.arguments.is_object()) call.arguments = Json::object();
    }
    return calls;
}

void SessionLoop::emit(const Json& event) {
    if (session_.on_event) session_.on_event(loop_event_to_agent_event(session_.session_id, event));
}

}  // namespace wsi
