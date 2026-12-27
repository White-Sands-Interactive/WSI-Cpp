#pragma once

#include "mcp.hpp"
#include "wsi/testing.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace wsi {

AgentEvent loop_event_to_agent_event(const std::string& session_id, const Json& event);

struct SubgoalBoard;

class SessionLoop {
 public:
    SessionLoop(const StartSession& session, std::shared_ptr<testing::Model> model);
    ~SessionLoop();

    void start();
    void request_stop();
    void stop();

 private:
    void run();
    /// One turn: subgoal calls are free, and the first action gets one retry.
    TurnReport play_turn(const Json& action_tools, const std::string& view);
    std::vector<testing::ToolCall> decide(const Json& tools, const Json& messages, TokenUsage& usage);
    /// Play one action. The first value is the error, empty when it worked.
    std::pair<std::string, detail::ToolPayload> play(const testing::ToolCall& call);
    void use_subgoal(const testing::ToolCall& call, Json& messages);
    std::string instructions() const;
    bool is_move(const std::string& name) const;
    void emit(const Json& event);

    StartSession session_;
    std::shared_ptr<testing::Model> model_;
    std::unique_ptr<SubgoalBoard> board_;
    detail::McpClient client_;
    std::atomic<bool> stopped_{false};
    std::thread thread_;
};

}  // namespace wsi
