// World. The same checks exist in the other four SDKs, and world-fixture.json is the same file in each.

#include "support.hpp"
#include "wsi/testing.hpp"
#include "wsi/world.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>

namespace {

using Clock = std::chrono::steady_clock;
using wsi::Json;

class FakeBody : public wsi::Body {
 public:
    explicit FakeBody(double x, double y = 0) : at_{x, y} {}

    std::vector<std::string> said;
    std::vector<std::pair<std::string, std::optional<double>>> played;
    /// Every thread that touched this body.
    mutable std::set<std::thread::id> threads;
    /// move_to throws.
    bool broken = false;
    /// move_to forgets its callback.
    bool forgetful = false;

    wsi::Position position() const override {
        threads.insert(std::this_thread::get_id());
        return at_;
    }

    void move_to(const wsi::Position& goal, std::function<void(bool)> done) override {
        if (broken) throw std::runtime_error("no path");
        if (forgetful) return;
        at_ = goal;
        done(true);
        // Only the first answer counts.
        done(false);
    }

    void stop() override {}

    std::optional<std::string> say(const std::string& text, const std::optional<wsi::Position>&) override {
        said.push_back(text);
        return {};
    }

    bool walk_toward(const wsi::Position& goal) override {
        at_ = goal;
        return true;
    }

    void emote(const std::string& name, std::optional<double> seconds) override { played.emplace_back(name, seconds); }

 private:
    wsi::Position at_;
};

/// What the fake server knows about one character.
struct Session {
    wsi::StartOptions options;
    wsi::ReflectedPlayer player;
    std::vector<std::string> views;
    std::vector<std::string> observed;
    int turns = 0;
    std::atomic<int> stops{0};
    std::atomic<int> starts{0};

    bool saw(const std::string& text) const {
        return std::find(observed.begin(), observed.end(), text) != observed.end();
    }

    Json act(const std::string& action, const Json& args) const {
        for (const auto& tool : player.actions) {
            if (tool.name == action) return tool.invoke(args);
        }
        throw std::runtime_error("no action " + action);
    }
};

/// Stands in for AgentServer. Its characters play a scripted list of tool calls, one per turn.
class FakeServer {
 public:
    std::vector<std::pair<std::string, Json>> script;
    /// May return an error for a turn.
    std::function<std::exception_ptr(int turn, int starts)> fail = [](int, int) { return std::exception_ptr{}; };
    /// Refuse the next start.
    std::atomic<bool> refuse{false};
    std::map<std::string, std::shared_ptr<Session>> sessions;

    Session& operator[](const std::string& name) { return *sessions.at(name); }

    wsi::detail::WorldStart start() {
        return [this](wsi::Player& player, const wsi::StartOptions& options) { return open(player, options); };
    }

 private:
    class Agent : public wsi::detail::WorldSession {
     public:
        Agent(FakeServer& server, std::shared_ptr<Session> session)
            : server_(server), session_(std::move(session)), starts_(session_->starts) {}

        void request_turn(std::function<void(const wsi::TurnOutcome&)> done) override {
            session_->options.invoke_on([this, session = session_, done = std::move(done)] {
                const auto turn = static_cast<std::size_t>(++session->turns);
                wsi::TurnOutcome outcome;
                outcome.error = server_.fail(session->turns, starts_);
                if (!outcome.error) {
                    session->views.push_back(session->player.see.invoke(Json::object()).dump());
                    const auto [action, args] = turn <= server_.script.size() ? server_.script[turn - 1]
                                                                              : std::pair{std::string("idle"), Json::object()};
                    wsi::TurnResult result;
                    result.action = action;
                    result.args = args;
                    result.result = session->act(action, args);
                    result.usage = {10, 2};
                    outcome.result = result;
                }
                done(outcome);
            });
        }
        bool is_busy() const override { return false; }
        void stop() override { ++session_->stops; }
        void observe(const std::string& text, const std::string&) override { session_->observed.push_back(text); }
        std::map<std::string, wsi::Relationship> relationships() const override { return {}; }
        wsi::Subscription on(wsi::EventListener) override { return {}; }

     private:
        FakeServer& server_;
        std::shared_ptr<Session> session_;
        int starts_;
    };

    std::shared_ptr<wsi::detail::WorldSession> open(wsi::Player& player, const wsi::StartOptions& options) {
        if (refuse.exchange(false)) throw std::runtime_error("platform restarting");
        std::lock_guard lock(mu_);
        auto& session = sessions[*options.name];
        if (!session) {
            session = std::make_shared<Session>();
            session->options = options;
            session->player = player.reflect();
        }
        ++session->starts;
        return std::make_shared<Agent>(*this, session);
    }

    std::mutex mu_;
};

/// Run frames until something is true.
void until(wsi::World& world, const std::string& label, const std::function<bool()>& ready) {
    const auto deadline = Clock::now() + std::chrono::seconds(8);
    while (!ready()) {
        if (Clock::now() > deadline) throw std::runtime_error("timed out waiting for " + label);
        world.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void run_for(wsi::World& world, double seconds) {
    const auto end = Clock::now() + std::chrono::duration<double>(seconds);
    until(world, "time to pass", [&] { return Clock::now() >= end; });
}

std::function<std::optional<wsi::Position>()> nowhere() {
    return [] { return std::optional<wsi::Position>{}; };
}

std::string refusal(const std::function<void()>& call) {
    try {
        call();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "nothing was refused";
}

std::vector<wsi::WorldEvent> of(const std::vector<wsi::WorldEvent>& events, const std::string& type) {
    std::vector<wsi::WorldEvent> found;
    for (const auto& event : events) {
        if (event.type == type) found.push_back(event);
    }
    return found;
}

/// A world that takes turns as fast as it can.
wsi::WorldOptions restless() {
    return {.name = "Test Town",
            .idle_seconds = 0.01,
            .turns_per_minute = 6000,
            .pause_when_empty = false,
            .retry_seconds = 0.01};
}

wsi::CharacterOptions named(const std::string& name, std::shared_ptr<FakeBody> body) {
    return {.id = name + "-id", .name = name, .body = std::move(body)};
}

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

void matches_every_sdk() {
    FakeServer server;
    wsi::World world(server.start(), {.name = "Sandy Shores",
                                      .about = "A small beach town.",
                                      .rules = "Be kind.",
                                      .clock = [] { return "Tuesday 14:30"; },
                                      .needs = {{"food", {.per_minute = 1, .start = 40}}}});
    world.add_place("cafe", {0, 0}, "Mia's cafe");
    world.add_place("pier", {200, 0});
    world.add_thing("juke_box", {.position = {2, 0},
                                 .activities = {{"dance", {.description = "Dance", .status = "dancing", .shared = true}}},
                                 .place = "cafe"});
    world.add_thing("stove", {.position = {4, 0},
                              .activities = {{"cook", {.description = "Cook a meal", .needs = "flour"}},
                                             {"clean", {.description = "Clean it"}}},
                              .place = "cafe"});
    world.add_character({.id = "mia-id",
                         .name = "Mia",
                         .body = std::make_shared<FakeBody>(0),
                         .home = "cafe",
                         .instructions = "Speak softly.",
                         .carrying = {"coffee"}});
    world.add_character(named("Finn", std::make_shared<FakeBody>(10.4))).set_status("fishing");
    world.thing("stove")->used_by = "Finn";
    world.add_person("Alex", [] { return wsi::Position{0, 5}; });
    world.start_person_activity("Alex", "juke_box", "dance");

    const Session& mia = server["Mia"];
    nlohmann::json actual;
    actual["guide"] = *mia.options.instructions;
    actual["view"] = nlohmann::json(mia.player.see.invoke(Json::object()));
    actual["actions"] = nlohmann::json::array();
    for (const auto& tool : mia.player.actions) {
        nlohmann::json args = nlohmann::json::array();
        for (const auto& [name, schema] : tool.descriptor.at("inputSchema").at("properties").items()) {
            nlohmann::json arg{{"name", name}};
            if (schema.contains("enum")) arg["enum"] = nlohmann::json(schema.at("enum"));
            args.push_back(arg);
        }
        actual["actions"].push_back({{"name", tool.name}, {"description", tool.description}, {"args", args}});
    }
    std::ifstream file(WSI_WORLD_FIXTURE);
    nlohmann::json expected = nlohmann::json::parse(file);
    // This SDK publishes actions by name.
    std::sort(expected["actions"].begin(), expected["actions"].end(),
              [](const auto& a, const auto& b) { return a.at("name") < b.at("name"); });
    if (actual != expected) throw std::runtime_error(nlohmann::json::diff(expected, actual).dump(2));
    const auto& say = mia.player.actions.at(8);
    CHECK(say.name == "say");
    CHECK(say.descriptor.at("inputSchema").at("properties").at("text").at("description") ==
          "What you say, in your own voice.");
}

void turns_only_when_something_happens() {
    FakeServer server;
    server.script = {{"say", {{"text", "Hi Alex!"}, {"to", "Alex"}}},
                     {"use", {{"thing", "stove"}, {"activity", "cook"}}},
                     {"go_to", {{"place", "beach"}}}};
    wsi::World world(server.start(),
                     {.name = "Test Town", .idle_seconds = 600, .needs = {{"food", {.per_minute = 1, .start = 40}}}});
    world.add_place("cafe", {0, 0});
    world.add_place("beach", {200, 0});
    world.add_thing("stove", {.position = {2, 0},
                              .activities = {{"cook",
                                              {.description = "Cook a meal",
                                               .seconds = 0.1,
                                               .effects = {{"food", 50}},
                                               .gives = "meal"}}},
                              .place = "cafe"});
    auto body = std::make_shared<FakeBody>(0);
    auto& mia = world.add_character(named("Mia", body));
    const Session& session = server["Mia"];
    CHECK(session.options.player_id == "Mia-id");
    CHECK(session.options.memory && session.options.own_instructions && !session.options.subgoals);
    CHECK(session.options.max_actions == 3);

    // Somewhere else, nobody hears.
    wsi::Position alex{500, 0};
    world.add_person("Alex", [&] { return alex; });
    CHECK(world.say("Alex", "Anyone there?") == 0);
    CHECK(session.observed.empty());

    std::vector<wsi::WorldEvent> events;
    const auto listening = world.on([&](const wsi::WorldEvent& event) { events.push_back(event); });
    world.start();
    // Walking up is noticed, and speaking gets an answer.
    alex = {5, 0};
    until(world, "the greeting", [&] { return session.saw("Alex walked up to you."); });
    world.say("Alex", "Hello!");
    until(world, "an answer", [&] { return !body->said.empty(); });
    CHECK(body->said == std::vector<std::string>{"Hi Alex!"});
    const auto lines = of(events, "speech");
    CHECK(lines.size() == 2 && lines[1].speaker == "Mia" && lines[1].text == "Hi Alex!" && lines[1].to == "Alex");
    CHECK(session.views[0].find("Alex said to you: \\\"Hello!\\\"") != std::string::npos);

    // The next turn cooks. Finishing is a new reason to act, and that turn walks to the beach.
    mia.notice("test: act again", {.urgent = true});
    until(world, "the meal", [&] { return contains(mia.carrying, "meal"); });
    CHECK(mia.needs["food"] > 85);
    until(world, "the beach", [&] { return mia.place() == "beach"; });
    until(world, "the turn to end", [&] { return mia.turns == 3; });
    CHECK(mia.tokens == 36);
    CHECK(world.turns_used() == 3);
}

void doing_things_together() {
    FakeServer server;
    wsi::World world(server.start(), {.name = "Test Town", .follow_seconds = 1.5});
    world.add_place("plaza", {0, 0}, "", 20);
    world.add_place("pier", {100, 0}, "", 20);
    std::string finished;
    world.add_thing("boombox", {.position = {2, 0},
                                .activities = {{"dance",
                                                {.description = "Dance",
                                                 .seconds = 0.3,
                                                 .emote = "dance",
                                                 .done = [&](wsi::Character& who, const wsi::Thing& thing) {
                                                     finished = who.name() + " " + thing.id;
                                                 },
                                                 .shared = true}}},
                                .place = "plaza"});
    world.add_thing("bed", {.position = {-5, 0},
                            .activities = {{"sleep", {.description = "Sleep", .seconds = 0.1}}},
                            .place = "plaza"});
    world.add_thing("rod", {.position = {100, 0},
                            .activities = {{"fish", {.description = "Fish", .seconds = 0.3, .gives = "fish", .shared = true}}},
                            .place = "pier"});
    auto body = std::make_shared<FakeBody>(0, 5);
    auto options = named("Juno", body);
    options.actions = {{.name = "spin",
                        .description = "Spin around",
                        .args = {wsi::integer("times")},
                        .run = [](wsi::Character& who, const Json& args) -> Json {
                            return who.name() + " spins " + std::to_string(args.at("times").get<int>()) + " times";
                        }}};
    auto& juno = world.add_character(options);
    auto& finn = world.add_character(named("Finn", std::make_shared<FakeBody>(60)));
    wsi::Position alex{1, 1};
    world.add_person("Alex", [&] { return alex; });
    world.add_person("Al", nowhere());
    std::vector<wsi::WorldEvent> events;
    const auto listening = world.on([&](const wsi::WorldEvent& event) { events.push_back(event); });
    Session& juno_session = server["Juno"];
    Session& finn_session = server["Finn"];

    CHECK(juno_session.act("spin", {{"times", 2}}) == "Juno spins 2 times");
    CHECK(refusal([&] { juno_session.act("go_to", {{"place", "moon"}}); }) == "place: expected one of 'plaza', 'pier'");

    // A player starts dancing. Juno joins, and they dance together.
    world.start_person_activity("Alex", "boombox", "dance");
    CHECK(juno_session.saw("Alex started dance at the boombox."));
    CHECK(juno_session.act("join", {{"person", " alex "}}).dump() ==
          R"({"started":"dance","takes_seconds":0.3,"with":"Alex"})");
    CHECK(juno_session.saw("You and Alex are dance together at the boombox."));
    // Someone with a similar name leaving changes nothing.
    world.remove_person("Al");
    const auto together = of(events, "together");
    CHECK(together.size() == 1 && together[0].character == "Juno" && together[0].person == "Alex" &&
          together[0].thing == "boombox" && together[0].activity == "dance");
    CHECK(body->played.size() == 1 && body->played[0].first == "dance" && body->played[0].second == 0.3);
    until(world, "the dance", [&] { return juno_session.saw("You finished: dance at boombox, together with Alex."); });
    CHECK(finished == "Juno boombox");

    world.stop_person_activity("Alex");
    CHECK(refusal([&] { juno_session.act("join", {{"person", "Alex"}}); }) == "Alex is not doing anything you can join");
    CHECK(refusal([&] { juno_session.act("invite", {{"person", "Alex"}, {"thing", "bed"}, {"activity", "sleep"}}); }) ==
          "sleep is not something you can do together");

    // Finn invites Alex fishing: Finn goes and starts, then Alex arrives and joins.
    CHECK(finn_session.act("invite", {{"person", "Alex"}, {"thing", "rod"}, {"activity", "fish"}}).at("invited") == "Alex");
    const auto invites = of(events, "invite");
    CHECK(invites.size() == 1 && invites[0].from == "Finn" && invites[0].to == "Alex" && invites[0].place == "pier" &&
          invites[0].text == "fish");
    until(world, "Finn to start", [&] { return finn.status() == "fish"; });
    alex = {99, 1};
    world.start_person_activity("Alex", "rod", "fish");
    CHECK(finn_session.saw("You and Alex are fish together at the rod."));
    until(world, "a fish", [&] { return contains(finn.carrying, "fish"); });
    world.stop_person_activity("Alex");

    // give walks over by itself.
    alex = {70, 0};
    CHECK(finn_session.act("give", {{"item", "fish"}, {"to", "Alex"}}).dump() ==
          R"({"walking_to":"Alex","will_give":"fish"})");
    until(world, "the gift", [&] { return finn_session.saw("You walked over and gave fish to Alex."); });
    CHECK(world.carried_by("Alex") == std::vector<std::string>{"fish"});

    // follow keeps up, and ends after follow_seconds.
    alex = {40, 0};
    CHECK(juno_session.act("follow", {{"person", "Alex"}}).dump() == R"({"following":"Alex","for_seconds":1.5})");
    until(world, "Juno to catch up", [&] { return std::abs(body->position().x - alex.x) < 8; });
    until(world, "the walk to end", [&] { return juno_session.saw("You stopped walking with Alex."); });
    const auto follows = of(events, "follow");
    CHECK(follows.size() == 2 && follows[0].on && !follows[1].on);
    CHECK(!juno.status());
}

void arriving_together() {
    FakeServer server;
    wsi::World world(server.start(), {.name = "Test Town"});
    world.add_place("pier", {60, 0});
    auto body = std::make_shared<FakeBody>(0);
    world.add_character(named("Juno", body));
    wsi::Position alex{5, 0};
    world.add_person("Alex", [&] { return alex; });
    Session& session = server["Juno"];
    session.act("follow", {{"person", "Alex"}});
    alex = {60, 0};
    until(world, "the pier", [&] { return session.saw("You and Alex arrived at pier together."); });
    alex = {900, 0};
    until(world, "the loss", [&] { return session.saw("You lost sight of Alex."); });
}

void broken_bodies() {
    for (const bool forgetful : {false, true}) {
        FakeServer server;
        std::vector<std::string> warnings;
        wsi::World world(server.start(),
                         {.name = "Test Town", .warn = [&](const std::string& line) { warnings.push_back(line); }});
        world.add_thing("stove", {.position = {50, 0}, .activities = {{"cook", {.description = "Cook"}}}});
        auto body = std::make_shared<FakeBody>(0);
        body->broken = !forgetful;
        body->forgetful = forgetful;
        auto& mia = world.add_character(named("Mia", body));
        server["Mia"].act("use", {{"thing", "stove"}, {"activity", "cook"}});
        until(world, "the report", [&] { return server["Mia"].saw("You could not reach stove."); });
        CHECK(!mia.status());
        CHECK(world.thing("stove")->used_by.empty());
        CHECK(warnings == (forgetful ? std::vector<std::string>{}
                                     : std::vector<std::string>{"Mia: body failed: no path"}));
    }
}

void retries_and_an_empty_world() {
    FakeServer server;
    server.fail = [](int turn, int) {
        return turn <= 2 ? std::make_exception_ptr(std::runtime_error("vendor reset")) : std::exception_ptr{};
    };
    std::vector<std::string> warnings;
    wsi::World world(server.start(), {.name = "Test Town",
                                      .idle_seconds = 600,
                                      .retry_seconds = 0.1,
                                      .warn = [&](const std::string& line) { warnings.push_back(line); }});
    auto& juno = world.add_character(named("Juno", std::make_shared<FakeBody>(0)));
    juno.notice("wake up", {.urgent = true});
    world.start();
    run_for(world, 0.8);
    CHECK(server["Juno"].turns == 0);
    world.add_person("Alex", nowhere());
    until(world, "a third try", [&] { return juno.tokens > 0; });
    CHECK(server["Juno"].turns == 3);
    CHECK(warnings == std::vector<std::string>{"Juno turn failed: vendor reset (1 in a row), retrying in 0.1s",
                                               "Juno turn failed: vendor reset (2 in a row), retrying in 0.3s"});
}

void replaces_a_dead_session(std::exception_ptr failure) {
    FakeServer server;
    server.fail = [&](int, int starts) { return starts > 1 ? std::exception_ptr{} : failure; };
    wsi::World world(server.start(), restless());
    std::vector<wsi::WorldEvent> events;
    const auto listening = world.on([&](const wsi::WorldEvent& event) { events.push_back(event); });
    auto& mia = world.add_character(named("Mia", std::make_shared<FakeBody>(0)));
    mia.notice("wake up", {.urgent = true});
    // The first new session is refused, so it is asked for again.
    server.refuse = true;
    world.start();
    until(world, "a turn", [&] { return mia.tokens > 0; });
    CHECK(of(events, "restarted").size() == 1);
    CHECK(server["Mia"].starts == 2);
}

void a_lost_connection_stops_the_world() {
    FakeServer server;
    server.fail = [](int, int) { return std::make_exception_ptr(wsi::ConnectionLostError("gone")); };
    std::vector<std::string> warnings;
    auto options = restless();
    options.warn = [&](const std::string& line) { warnings.push_back(line); };
    wsi::World world(server.start(), options);
    world.add_character(named("Mia", std::make_shared<FakeBody>(0))).notice("wake up", {.urgent = true});
    world.start();
    until(world, "the world to stop", [&] { return contains(warnings, "stopped giving turns: gone"); });
    run_for(world, 0.8);
    CHECK(server["Mia"].turns == 1);
}

void pause_and_resume() {
    FakeServer server;
    std::vector<wsi::WorldEvent> events;
    {
        wsi::World world(server.start(), restless());
        const auto listening = world.on([&](const wsi::WorldEvent& event) { events.push_back(event); });
        world.add_character(named("Mia", std::make_shared<FakeBody>(0))).notice("wake up", {.urgent = true});
        Session& session = server["Mia"];
        world.start();
        until(world, "a turn", [&] { return session.turns > 0; });
        world.pause();
        run_for(world, 0.1);
        const int turns = session.turns;
        run_for(world, 0.7);
        CHECK(session.turns == turns && session.stops == 1 && session.starts == 1);
        world.resume();
        until(world, "another turn", [&] { return session.turns > turns; });
        CHECK(session.starts == 2);
        CHECK(of(events, "restarted").empty());
    }
    // The world closes its sessions when it goes away.
    CHECK(server["Mia"].stops == 3);
}

/// A real AgentServer, whose loop calls the tools from its own threads.
void bodies_are_only_touched_on_the_game_thread() {
    using wsi::testing::call;
    wsi::AgentServer agents(wsi::AgentServerOptions{
        .inline_platform = wsi::testing::create_test_platform_decisions(
            {{call("say", {{"text", "Hello"}, {"to", ""}}), call("go_to", {{"place", "pier"}})}}),
        .memory = false});
    auto options = restless();
    options.idle_seconds = 600;
    wsi::World world(agents, options);
    world.add_place("pier", {50, 0});
    std::vector<wsi::WorldEvent> events;
    const auto listening = world.on([&](const wsi::WorldEvent& event) { events.push_back(event); });
    auto body = std::make_shared<FakeBody>(0);
    auto options_mia = named("Mia", body);
    options_mia.id = "3f6c2d1e-8b7a-4c5d-9e0f-1a2b3c4d5e6f";
    auto& mia = world.add_character(options_mia);
    mia.notice("wake up", {.urgent = true});
    world.start();
    until(world, "the pier", [&] { return mia.place() == "pier"; });
    until(world, "the events", [&] { return of(events, "action").size() == 2; });
    const auto actions = of(events, "action");
    CHECK(actions[0].action == "say" && actions[1].action == "go_to" && actions[1].args.at("place") == "pier");
    CHECK(body->said == std::vector<std::string>{"Hello"});
    CHECK(body->threads == std::set<std::thread::id>{std::this_thread::get_id()});

    // The game leaves while a turn is being played, without another frame.
    world.pause();
    world.resume();
    run_for(world, 0.1);
    mia.notice("again", {.urgent = true});
    until(world, "a turn to begin", [&] { return of(events, "thinking").back().on; });
}

void speech_is_clipped_between_characters() {
    FakeServer server;
    wsi::World world(server.start(), {.name = "Test Town"});
    auto body = std::make_shared<FakeBody>(0);
    world.add_character(named("Mia", body));
    std::string text = "  ";
    for (int i = 0; i < 300; ++i) text += "é";
    server["Mia"].act("say", {{"text", text}, {"to", ""}});
    std::string expected;
    for (int i = 0; i < 237; ++i) expected += "é";
    CHECK(body->said.at(0) == expected + "...");
    CHECK(refusal([&] { server["Mia"].act("say", {{"text", "  "}, {"to", ""}}); }) == "say needs some text");
}

}  // namespace

int main() {
    test("the guide, actions and view match every SDK", matches_every_sdk);
    test("a character gets turns only when something happens", turns_only_when_something_happens);
    test("characters and players do things together", doing_things_together);
    test("a follower notices where they arrive", arriving_together);
    test("a body that fails does not leave a character stuck", broken_bodies);
    test("a failed turn is retried soon, and an empty world takes no turns", retries_and_an_empty_world);
    test("an ended session is replaced",
         [] { replaces_a_dead_session(std::make_exception_ptr(wsi::SessionEndedError("ended"))); });
    test("a session that keeps timing out is replaced",
         [] { replaces_a_dead_session(std::make_exception_ptr(wsi::TurnTimeoutError("timed out"))); });
    test("a lost connection stops the world", a_lost_connection_stops_the_world);
    test("pause closes sessions and resume opens new ones", pause_and_resume);
    test("bodies are only touched on the game thread", bodies_are_only_touched_on_the_game_thread);
    test("speech is clipped between characters", speech_is_clipped_between_characters);
    return g_failed == 0 ? 0 : 1;
}
