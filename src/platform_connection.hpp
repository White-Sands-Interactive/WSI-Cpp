#pragma once

#include "mcp.hpp"
#include "wsi/logger.hpp"

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace wsi {

class PlatformConnection {
 public:
    struct Waiter;

    PlatformConnection(std::string url, std::string platform_key, Logger logger,
                       std::function<void(const Json&)> on_envelope, std::function<void()> on_disconnect,
                       std::function<void()> on_reconnect, std::function<void(std::exception_ptr)> on_error,
                       std::function<std::vector<std::pair<std::string, std::string>>()> sessions,
                       std::function<void(const std::string& session_id, const std::string& message)> on_session_lost,
                       std::function<void(const std::string& reason)> on_give_up);
    ~PlatformConnection();

    PlatformConnection(const PlatformConnection&) = delete;
    PlatformConnection& operator=(const PlatformConnection&) = delete;

    void connect();
    void send(const Json& envelope);
    /// Register before sending, then wait() on what this returns. The answer can arrive in between.
    std::shared_ptr<Waiter> begin_wait(const std::string& session_id, const std::string& kind, int timeout_ms = 15000);
    void wait(const std::shared_ptr<Waiter>& waiter);
    void cancel_wait(const std::string& session_id, const std::string& kind);
    std::shared_ptr<detail::SessionMuxTransport> create_transport(const std::string& session_id);
    void close();

 private:
    void net_main();
    void hello();
    bool reconnect();
    void give_up(std::exception_ptr error, const std::string& reason);
    void resume_sessions();
    void dispatch(const Json& envelope);
    void settle(const std::string& key, const Json* envelope, std::exception_ptr error);
    void fail_waiters(std::exception_ptr error);
    void flush_outbox();
    void start_heartbeat();
    void stop_heartbeat();
    std::string key_for(const std::string& session_id, const std::string& kind) const;

    std::string url_;
    std::string platform_key_;
    std::string client_id_;
    Logger logger_;
    std::function<void(const Json&)> on_envelope_;
    std::function<void()> on_disconnect_;
    std::function<void()> on_reconnect_;
    std::function<void(std::exception_ptr)> on_error_;
    std::function<std::vector<std::pair<std::string, std::string>>()> sessions_;
    std::function<void(const std::string& session_id, const std::string& message)> on_session_lost_;
    std::function<void(const std::string& reason)> on_give_up_;

    struct State;
    std::unique_ptr<State> state_;
};

}  // namespace wsi
