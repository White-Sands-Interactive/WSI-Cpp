#pragma once

#include "wsi/agent_server.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>

namespace wsi {

class TurnGate {
 public:
    TurnGate();
    void wait_for_turn();
    TurnReport run_turn(std::optional<int> timeout_ms, AbortSignal* signal);
    /// The two halves of run_turn. begin_turn returns at once and throws when a turn is being played.
    void begin_turn(AbortSignal* signal);
    TurnReport await_turn(std::optional<int> timeout_ms, AbortSignal* signal);
    /// True while a turn is being played.
    bool busy() const;
    void complete_turn(const TurnReport& report);
    void fail_turn(std::exception_ptr error);
    void reset();
    /// End the session for good. This turn and every later one throw `error`.
    void end(std::exception_ptr error);
    bool stopped() const;

 private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace wsi
