// Behavior every White Sands SDK shares. The same checks exist in the other four.

#include "support.hpp"
#include "wsi/testing.hpp"

#include <atomic>
#include <future>
#include <set>

namespace {

const std::string kAda = "3f6c2d1e-8b7a-4c5d-9e0f-1a2b3c4d5e6f";

using Clock = std::chrono::steady_clock;

/// Events from any thread, in the order they arrived.
class Events {
 public:
    wsi::EventListener listener() {
        return [this](const wsi::AgentEvent& event) {
            std::lock_guard lock(mu_);
            events_.push_back(event);
        };
    }

    std::vector<wsi::AgentEvent> of(const std::string& type) const {
        std::lock_guard lock(mu_);
        std::vector<wsi::AgentEvent> found;
        for (const auto& event : events_) {
            if (event.type == type) found.push_back(event);
        }
        return found;
    }

    std::size_t count(const std::string& type) const { return of(type).size(); }

 private:
    mutable std::mutex mu_;
    std::vector<wsi::AgentEvent> events_;
};

wsi::AgentServerOptions online(const FakePlatform& platform, Events& events) {
    return wsi::AgentServerOptions{
        .platform_key = "pk_test", .on_event = events.listener(), .memory = false, .platform_url = platform.url()};
}

wsi::AgentServerOptions offline(std::shared_ptr<wsi::InlinePlatform> platform) {
    return wsi::AgentServerOptions{.inline_platform = std::move(platform), .memory = false};
}

template <typename Error, typename Fn>
std::string message_of(Fn fn) {
    try {
        fn();
    } catch (const Error& error) {
        return error.what();
    }
    throw std::runtime_error("expected an error");
}

class Counter : public wsi::Player {
 public:
    Counter() {
        bind_see(&Counter::see);
        bind(&Counter::move, "move", "Move", wsi::names("dx"));
        bind(&Counter::crash, "crash", "Crash");
    }

    int x = 0;
    /// Every thread that ran one of these methods.
    std::set<std::thread::id> threads;

    wsi::Json see() {
        threads.insert(std::this_thread::get_id());
        return wsi::Json{{"x", x}};
    }

    wsi::Json move(int dx) {
        threads.insert(std::this_thread::get_id());
        x += dx;
        return wsi::Json{{"x", x}};
    }

    wsi::Json crash() { throw std::runtime_error("crashed"); }
};

class Mover : public wsi::testing::Model {
 public:
    wsi::testing::ModelDecision decide(const std::string&, const wsi::Json&, const wsi::Json&) override {
        return {wsi::testing::call("move", {{"dx", 1}})};
    }
};

/// Fails its first request, then moves. Keeps the tool names it was last offered.
class Flaky : public Mover {
 public:
    wsi::Json tools;

    wsi::testing::ModelDecision decide(const std::string& instructions, const wsi::Json& offered,
                                       const wsi::Json& messages) override {
        if (tools.is_null()) {
            tools = wsi::Json::array();
            throw std::runtime_error("rate limited");
        }
        tools = wsi::Json::array();
        for (const auto& tool : offered) tools.push_back(tool.at("name"));
        return Mover::decide(instructions, offered, messages);
    }
};

/// Tasks a game runs once a frame.
class FrameQueue {
 public:
    wsi::Executor executor() {
        return [this](std::function<void()> task) {
            std::lock_guard lock(mu_);
            tasks_.push_back(std::move(task));
        };
    }

    void run() {
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard lock(mu_);
            tasks.swap(tasks_);
        }
        for (const auto& task : tasks) task();
    }

    std::size_t size() const {
        std::lock_guard lock(mu_);
        return tasks_.size();
    }

 private:
    mutable std::mutex mu_;
    std::vector<std::function<void()>> tasks_;
};

wsi::TurnResult five_seconds(wsi::AgentHandle& agent) { return agent.turn(wsi::TurnOptions{.timeout_ms = 5000}); }

}  // namespace

int main() {
    test("the reported version is the package version",
         [] { CHECK(std::string(wsi::kSdkVersion) == WSI_PACKAGE_VERSION); });

    test("a refused start throws the platform's reason at once", [] {
        FakePlatform platform;
        platform.refuse_starts("this game has no such character");
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        const auto began = Clock::now();
        const auto reason = message_of<std::runtime_error>(
            [&] { agents.start(pawn, wsi::StartOptions{.player_id = kAda}); });
        CHECK(reason == "this game has no such character");
        CHECK(Clock::now() - began < std::chrono::seconds(1));
    });

    test("bad options are refused before connecting", [] {
        FakePlatform platform;
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        for (int actions : {0, 5}) {
            CHECK(message_of<std::runtime_error>([&] {
                      agents.start(pawn, wsi::StartOptions{.max_actions = actions, .player_id = kAda});
                  }) == "maxActions must be from 1 to 4");
        }
        CHECK(message_of<std::runtime_error>([&] { agents.start(pawn); }).find("playerId is required") == 0);
        CHECK(platform.socket_count() == 0);
    });

    test("a login refused on reconnect fails turns at once", [] {
        FakePlatform platform;
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        auto agent = agents.start(pawn, wsi::StartOptions{.player_id = kAda});
        auto turn = std::async(std::launch::async, [&] {
            return message_of<wsi::ConnectionLostError>([&] { five_seconds(agent); });
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        platform.refuse_logins("AUTH", "key revoked");
        platform.abort_first();
        CHECK(turn.get().find("key revoked") != std::string::npos);
        message_of<wsi::ConnectionLostError>([&] { five_seconds(agent); });
        wait_until([&] { return events.count("connectionLost") == 1; });
        CHECK(events.of("connectionLost")[0].error == "key revoked");
    });

    test("a socket that drops during a resume is retried once", [] {
        FakePlatform platform;
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        auto agent = agents.start(pawn, wsi::StartOptions{.player_id = kAda});
        platform.drop_resumes(1);
        platform.abort_first();
        wait_until([&] { return events.count("reconnected") == 1; });
        CHECK(events.count("disconnected") == 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(platform.socket_count() == 3);
        CHECK(events.count("reconnected") == 1);
    });

    test("interrupt leaves a waiting turn unfinished and close returns promptly", [] {
        FakePlatform platform;
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        auto agent = agents.start(pawn, wsi::StartOptions{.player_id = kAda});
        auto turn = std::async(std::launch::async, [&] { five_seconds(agent); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        agents.interrupt();
        CHECK(turn.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout);
        CHECK(events.count("disconnected") == 0);
        CHECK(events.count("connectionLost") == 0);
        const auto began = Clock::now();
        agents.close();
        CHECK(Clock::now() - began < std::chrono::seconds(1));
        message_of<wsi::TurnFailedError>([&] { turn.get(); });
    });

    test("the handle keeps the active subgoals and says when it is busy", [] {
        FakePlatform platform;
        Events events;
        wsi::AgentServer agents(online(platform, events));
        Pawn pawn;
        auto agent = agents.start(pawn, wsi::StartOptions{.player_id = kAda});
        const auto send = [&](const std::string& action, wsi::Json args, const std::string& error = "") {
            wsi::Json event{{"type", "session_event"}, {"sessionId", agent.session_id()}, {"event", "subgoal"},
                            {"action", action},        {"args", std::move(args)}};
            if (!error.empty()) event["error"] = error;
            platform.send_latest(event.dump());
        };
        CHECK(!agent.is_busy());
        std::promise<wsi::TurnOutcome> outcome;
        agent.request_turn([&](const wsi::TurnOutcome& turn) { outcome.set_value(turn); });
        CHECK(agent.is_busy());
        send("add_subgoal", {{"id", "1"}, {"objective", "Find wood"}});
        send("add_subgoal", {{"id", "2"}, {"objective", "Build a raft"}});
        for (int note = 1; note <= 6; ++note) {
            send("update_subgoal", {{"id", "1"}, {"progress", "note " + std::to_string(note)}});
        }
        send("complete_subgoal", {{"id", "2"}});
        send("complete_subgoal", {{"id", "9"}}, "no active subgoal with id 9");
        wait_until([&] { return events.count("subgoal") == 10; });
        const auto active = agent.subgoals();
        CHECK(active.size() == 1);
        CHECK(active[0].objective == "Find wood");
        CHECK(active[0].progress == std::vector<std::string>{"note 2", "note 3", "note 4", "note 5", "note 6"});

        platform.send_latest(
            wsi::Json{{"type", "session_stopped"}, {"sessionId", agent.session_id()}}.dump());
        const auto ended = outcome.get_future().get();
        CHECK(!ended.ok());
        message_of<wsi::SessionEndedError>([&] { ended.get(); });
        CHECK(!agent.is_busy());
        CHECK(agent.subgoals().empty());
        std::promise<wsi::TurnOutcome> later;
        agent.request_turn([&](const wsi::TurnOutcome& turn) { later.set_value(turn); });
        message_of<wsi::SessionEndedError>([&] { later.get_future().get().get(); });
    });

    test("offline subgoals are not a move", [] {
        Events events;
        auto options = offline(wsi::testing::create_test_platform({
            wsi::testing::call("add_subgoal", {{"objective", " Reach five "}}),
            wsi::testing::call("update_subgoal", {{"id", 1}, {"progress", "started"}}),
            wsi::testing::call("complete_subgoal", {{"id", "7"}}),
            wsi::testing::call("move", {{"dx", 1}}),
            wsi::testing::call("complete_subgoal", {{"id", "1"}}),
            wsi::testing::call("move", {{"dx", 2}}),
        }));
        options.on_event = events.listener();
        wsi::AgentServer agents(options);
        Counter world;
        auto agent = agents.start(world);
        CHECK(agent.turn().attempts == 1);
        const auto active = agent.subgoals();
        CHECK(active.size() == 1);
        CHECK(active[0].id == "1");
        CHECK(active[0].objective == "Reach five");
        CHECK(active[0].progress == std::vector<std::string>{"started"});
        CHECK(events.of("subgoal").at(2).error == "no active subgoal with id 7");
        agent.turn();
        CHECK(agent.subgoals().empty());
        CHECK(world.x == 3);
    });

    test("offline can leave subgoals out, and a model that throws fails only the turn", [] {
        auto model = std::make_shared<Flaky>();
        wsi::AgentServer agents(offline(wsi::testing::create_test_platform(model)));
        Counter world;
        auto plain = agents.start(world, wsi::StartOptions{.subgoals = false});
        CHECK(message_of<wsi::TurnFailedError>([&] { plain.turn(); }) == "model request failed: rate limited");
        CHECK(plain.turn().action == "move");
        CHECK(model->tools == wsi::Json::array({"crash", "move"}));
        auto full = agents.start(world);
        full.turn();
        CHECK(model->tools ==
              wsi::Json::array({"crash", "move", "add_subgoal", "update_subgoal", "complete_subgoal"}));
    });

    test("offline plays several actions and stops at the first that fails", [] {
        const auto move = wsi::testing::call("move", {{"dx", 1}});
        wsi::AgentServer agents(offline(wsi::testing::create_test_platform_decisions(
            {{move, move, move}, {move, wsi::testing::call("crash"), move}, {move}})));
        Counter world;
        auto agent = agents.start(world, wsi::StartOptions{.max_actions = 2});
        CHECK(agent.turn().steps->size() == 2);
        CHECK(world.x == 2);
        const auto second = agent.turn();
        CHECK(second.action == "move");
        CHECK(!second.steps->at(0).error);
        CHECK(second.steps->at(1).error == "crashed");
        CHECK(!agent.turn().steps);
    });

    test("invoke_on runs the player and the callback on the game thread", [] {
        FrameQueue frames;
        auto options = offline(wsi::testing::create_test_platform({wsi::testing::call("move", {{"dx", 2}})}));
        options.invoke_on = frames.executor();
        wsi::AgentServer agents(options);
        Counter world;
        auto agent = agents.start(world);
        bool done = false;
        std::thread::id thread;
        agent.request_turn([&](const wsi::TurnOutcome& turn) {
            CHECK(turn.get().action == "move");
            thread = std::this_thread::get_id();
            done = true;
        });
        wait_until([&] {
            frames.run();
            return done;
        });
        CHECK(thread == std::this_thread::get_id());
        CHECK(world.threads == std::set<std::thread::id>{std::this_thread::get_id()});
    });

    test("stopping from the game thread does not wait for a call queued on it", [] {
        FrameQueue frames;
        auto options = offline(wsi::testing::create_test_platform({wsi::testing::call("move", {{"dx", 2}})}));
        options.invoke_on = frames.executor();
        wsi::AgentServer agents(options);
        Counter world;
        auto agent = agents.start(world);
        int delivered = 0;
        agent.request_turn([&](const wsi::TurnOutcome& turn) {
            CHECK(!turn.ok());
            ++delivered;
        });
        wait_until([&] { return frames.size() > 0; });
        const auto began = Clock::now();
        agent.stop();
        CHECK(Clock::now() - began < std::chrono::seconds(1));
        frames.run();
        CHECK(delivered == 1);
        CHECK(world.threads.empty());
    });

    test("a turn callback can ask for the next turn, and close waits for it", [] {
        wsi::AgentServer agents(offline(wsi::testing::create_test_platform(std::make_shared<Mover>())));
        Counter world;
        auto agent = agents.start(world);
        std::atomic<int> turns{0};
        std::function<void(const wsi::TurnOutcome&)> next = [&](const wsi::TurnOutcome& turn) {
            if (!turn.ok()) return;
            ++turns;
            agent.request_turn(next);
        };
        agent.request_turn(next);
        wait_until([&] { return turns >= 5; });
        agents.close();
        const int after = turns;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(turns == after);
    });

    if (g_failed != 0) {
        std::cerr << g_failed << " test(s) failed\n";
        return 1;
    }
    std::cout << "all tests passed\n";
    return 0;
}
