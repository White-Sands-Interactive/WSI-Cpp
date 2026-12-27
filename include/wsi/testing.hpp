#pragma once

#include "wsi/agent_server.hpp"

#include <memory>
#include <string>
#include <vector>

namespace wsi::testing {

struct ToolCall {
    std::string name;
    Json arguments = Json::object();
};

struct ModelDecision {
    ToolCall call;
    TokenUsage usage{1, 1};
    /// Further calls in the same reply. A turn plays up to StartOptions::max_actions game actions.
    std::vector<ToolCall> more{};
};

/// Ask the model for its next tool call. Throwing fails the turn, not the session.
class Model {
 public:
    virtual ~Model() = default;
    virtual ModelDecision decide(const std::string& instructions, const Json& tools, const Json& messages) = 0;
};

inline ToolCall call(std::string name, Json arguments = Json::object()) {
    return ToolCall{std::move(name), std::move(arguments)};
}

/// Inline platform. Every session shares the script, in order.
/// When the script runs out, the stand-in model calls wait.
std::shared_ptr<InlinePlatform> create_test_platform(std::vector<ToolCall> script);

/// One list of calls per model decision. A list with several game actions plays them in one turn,
/// up to StartOptions::max_actions.
std::shared_ptr<InlinePlatform> create_test_platform_decisions(std::vector<std::vector<ToolCall>> decisions);

/// Same loop, with a caller-supplied model. Sessions share that model.
std::shared_ptr<InlinePlatform> create_test_platform(std::shared_ptr<Model> model);

}  // namespace wsi::testing
