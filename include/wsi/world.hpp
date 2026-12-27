#pragma once

#include "wsi/agent_server.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

/// World: a living world on top of the agent player.
///
/// A game describes its world once: places, things characters can use, and the characters themselves.
/// World turns that into what each character sees and can do, decides when a character needs a turn,
/// and carries speech and events between characters and human players. The game does not write a view
/// or an action per character. Who a character is comes from its story in the White Sands web app.
///
/// World belongs to one thread, the one that calls update() every frame. Bodies, callbacks and event
/// listeners only run there. It behaves the same in all five SDKs: the guide text, the action names,
/// the view, the events and the defaults match.

namespace wsi {

class Character;
class World;

struct Position {
    double x = 0;
    double y = 0;
    double z = 0;
};

/// The emotes of a body that does not list its own.
std::vector<std::string> default_emotes();

/// How the game moves and shows one character. World calls it from update().
class Body {
 public:
    virtual ~Body() = default;

    virtual Position position() const = 0;

    /// Walk to a position. Call `done` once, from any thread: true on arrival, false when interrupted
    /// or unreachable. Dropping `done` without calling it counts as false.
    virtual void move_to(const Position& goal, std::function<void(bool reached)> done) = 0;

    virtual void stop() = 0;

    /// Show a spoken line. May return the text as shown, when the game filters it.
    virtual std::optional<std::string> say(const std::string& text, const std::optional<Position>& towards) = 0;

    /// Take a few steps towards a position without waiting. follow uses it to keep up smoothly.
    /// Return false when the body cannot, and follow uses move_to.
    virtual bool walk_toward(const Position& goal) {
        (void)goal;
        return false;
    }

    /// `seconds` is set when an activity plays the emote for its whole length.
    virtual void emote(const std::string& name, std::optional<double> seconds) {
        (void)name;
        (void)seconds;
    }

    virtual void face(const Position& position) { (void)position; }

    virtual void set_status(const std::optional<std::string>& status) { (void)status; }

    virtual std::vector<std::string> emotes() const { return default_emotes(); }
};

struct Thing;

struct Activity {
    std::string description;
    /// How long it takes.
    double seconds = 5;
    /// Shown while it runs, such as "making coffee". Defaults to the activity name.
    std::string status{};
    /// Change to the character's needs when it finishes, such as {"food", 40}.
    std::map<std::string, double> effects{};
    /// An item the character carries afterwards.
    std::string gives{};
    /// An item the character must carry. It is used up.
    std::string needs{};
    /// Emote played while it runs.
    std::string emote{};
    /// Called when it finishes.
    std::function<void(Character& character, const Thing& thing)> done{};
    /// Several people can do it at the same time, and doing it at the same time as someone else is
    /// noticed as doing it together. Otherwise one user at a time.
    bool shared = false;
};

struct Place {
    std::string name;
    Position position;
    std::string description;
    double radius = 22;
};

struct Thing {
    std::string id;
    std::string name;
    std::string place;
    Position position;
    std::map<std::string, Activity> activities;
    /// Who is using it for an activity that is not shared. Empty when it is free.
    std::string used_by;
};

struct ThingOptions {
    Position position;
    std::map<std::string, Activity> activities;
    /// The place it belongs to. Characters anywhere in that place see it.
    std::string place{};
    /// Defaults to the id with underscores as spaces.
    std::string name{};
};

/// An action only this game has. One with the name of a standard action replaces it.
struct CharacterAction {
    std::string name;
    std::string description;
    std::vector<ArgSpec> args;
    std::function<Json(Character& character, const Json& args)> run;
};

struct CharacterOptions {
    /// Character ID from the web app.
    std::string id;
    std::string name;
    std::shared_ptr<Body> body;
    /// The name of the place it lives in.
    std::string home{};
    std::string goal{};
    /// Added to the guide, for this character only.
    std::string instructions{};
    std::vector<std::string> carrying{};
    /// Actions only this game has, added to the standard ones.
    std::vector<CharacterAction> actions{};
};

/// A need every character has. 100 is satisfied, 0 is desperate.
struct Need {
    /// How fast it falls.
    double per_minute = 0;
    /// Leave it out for a random start from 55 to 90.
    std::optional<double> start{};
};

struct NoticeOptions {
    /// Who it is about, for the character's memory.
    std::string about{};
    /// Ask for a turn.
    bool turn = false;
    /// Ask for a turn now.
    bool urgent = false;
};

struct WorldOptions {
    std::string name;
    /// One or two sentences about the world, for every character.
    std::string about{};
    /// Extra rules of the game, in plain words.
    std::string rules{};
    /// The time of day as text, such as "Tuesday 14:30, afternoon".
    std::function<std::string()> clock{};
    /// How far speech carries, and how far a character sees.
    double hearing = 35;
    double sight = 80;
    /// A character with nothing to react to gets a turn about this often.
    double idle_seconds = 45;
    /// Idle turns are this many times rarer when no human is within active_radius.
    double far_slowdown = 3;
    double active_radius = 120;
    /// A character with no human within active_radius waits this many seconds before a turn for something
    /// it did itself. 0 turns it off.
    double far_delay = 20;
    /// A human who comes this close is noticed. 0 turns it off.
    double greet_distance = 12;
    /// Cap on turns per minute for the whole world.
    double turns_per_minute = 30;
    /// Actions per turn, 1 to 4.
    int max_actions = 3;
    std::map<std::string, Need> needs{};
    /// Each character replies at most chat_replies times per chat_pause seconds to another character.
    int chat_replies = 2;
    double chat_pause = 90;
    /// Keep memory and relationships on the platform.
    bool memory = true;
    /// No turns at all while no human is in the world, so an empty world spends nothing.
    bool pause_when_empty = true;
    /// After a failed turn, wait this long before the next try. Each further failure in a row waits three
    /// times longer, up to idle_seconds.
    double retry_seconds = 3;
    /// How long follow keeps walking with someone.
    double follow_seconds = 120;
    /// Receives warnings.
    std::function<void(const std::string& message)> warn{};
};

/// Something that happened in the world. `type` says which other fields are set:
///
/// - `speech`: speaker, text, to (empty when nobody was addressed)
/// - `status`: character, status (empty optional when it is free again)
/// - `action`: character, action, args
/// - `thinking`: character, on
/// - `turn`: character, ok, and result or error
/// - `relationship`: character, about, affinity, label, change, because
/// - `memory`: character, about, note
/// - `give`: from, to, item
/// - `emote`: character, emote
/// - `together`: character, person, thing, activity. A character and a player do a shared activity at the same time
/// - `invite`: from, to, thing, activity, place, text. A character invites a player to do something with it
/// - `follow`: character, person, on. A character started or stopped walking with someone
/// - `restarted`: character. Its session ended and a new one was started
struct WorldEvent {
    std::string type;
    std::string character{};
    std::string person{};
    std::string speaker{};
    std::string from{};
    std::string to{};
    std::string text{};
    std::string item{};
    std::string emote{};
    std::string thing{};
    std::string activity{};
    std::string place{};
    std::optional<std::string> status{};
    std::string action{};
    Json args = nullptr;
    std::string about{};
    std::string note{};
    int affinity = 0;
    std::string label{};
    int change = 0;
    std::string because{};
    bool on = false;
    bool ok = false;
    std::optional<TurnResult> result{};
    std::string error{};
};

using WorldListener = std::function<void(const WorldEvent&)>;

namespace detail {

class WorldQueue;

/// The part of AgentHandle that World uses, so tests can stand in for it.
class WorldSession {
 public:
    virtual ~WorldSession() = default;
    virtual void request_turn(std::function<void(const TurnOutcome&)> done) = 0;
    virtual bool is_busy() const = 0;
    virtual void stop() = 0;
    virtual void observe(const std::string& text, const std::string& about) = 0;
    virtual std::map<std::string, Relationship> relationships() const = 0;
    virtual Subscription on(EventListener listener) = 0;
};

using WorldStart = std::function<std::shared_ptr<WorldSession>(Player& player, const StartOptions& options)>;

/// A human player in the world.
struct Person {
    std::string name;
    std::function<std::optional<Position>()> position;
    std::vector<std::string> carrying;
    Thing* thing = nullptr;
    std::string activity;
};

}  // namespace detail

/// One character in a World.
class Character {
 public:
    ~Character();
    Character(const Character&) = delete;
    Character& operator=(const Character&) = delete;

    const std::string& name() const { return name_; }
    Position position() const { return body_->position(); }
    /// The place it is in.
    std::optional<std::string> place() const;
    /// What it is doing, as text. Empty when it is free.
    const std::optional<std::string>& status() const { return status_; }
    void set_status(std::optional<std::string> status);

    /// Tell this character something happened. It goes into its memory and its next view.
    void notice(const std::string& text, const NoticeOptions& options = {});

    /// How this character feels about someone, from the platform.
    Relationship feeling_for(const std::string& name) const;

    std::vector<std::string> carrying;
    std::map<std::string, double> needs;
    /// Turns taken, and the tokens they used.
    int turns = 0;
    long tokens = 0;

 private:
    friend class World;
    struct Follow;
    struct Doing {
        Thing* thing = nullptr;
        std::string activity;
        bool started = false;
    };

    Character(World& world, CharacterOptions options);

    void build_tools(const std::vector<CharacterAction>& custom);
    Json view();
    void use_body(const std::function<void(Body&)>& call);
    void wake_in(double seconds);
    bool may_reply_to_character();
    int interrupt();
    void end_doing();
    void end_following();
    void move(const Position& goal, std::function<void(bool)> then);
    void walk(int token, const Position& goal, const std::string& status, std::function<void(bool)> then);
    void walk_over(const Position& at, const std::string& status, std::function<void(bool)> then);
    std::pair<std::string, Position> find(const std::string& person) const;
    void begin(int token, Thing& thing, const std::string& activity);
    void finish(int token, Thing& thing, const std::string& activity);
    void follow_step(const std::shared_ptr<Follow>& follow);
    void follow_moved(const std::shared_ptr<Follow>& follow, const Position& goal, double gap);
    void follow_ended(const std::shared_ptr<Follow>& follow, bool lost);
    bool hand_over(const std::string& item, const std::string& name);

    Json do_say(const std::string& text, const std::string& to);
    Json do_go_to(const std::string& place);
    Json do_approach(const std::string& person);
    Json do_use(const std::string& thing, const std::string& activity);
    Json do_join(const std::string& person);
    Json do_follow(const std::string& person);
    Json do_invite(const std::string& person, const std::string& thing, const std::string& activity);
    Json do_give(const std::string& item, const std::string& to);
    Json do_emote(const std::string& name);

    World& world_;
    std::string name_;
    std::shared_ptr<Body> body_;
    Player player_;
    StartOptions start_;
    std::shared_ptr<detail::WorldSession> agent_;
    /// A session another thread just opened, until update() takes it over.
    std::shared_ptr<detail::WorldSession> opened_;
    Subscription events_;
    std::optional<std::string> status_;
    std::vector<std::string> inbox_;
    std::optional<double> wake_;
    bool busy_ = false;
    std::map<std::string, double> greeted_;
    std::set<std::string> need_warned_;
    /// Turns in a row that failed, and that timed out.
    int failures_ = 0;
    int timeouts_ = 0;
    /// The session is gone. The next turn opens a new one first.
    bool needs_session_ = false;
    /// What it is doing, or walking to.
    std::optional<Doing> doing_;
    /// Players it has been told it is doing this with.
    std::set<std::string> together_;
    /// Goes up with every new movement, so an older one knows it was replaced.
    int task_ = 0;
    std::string following_;
    int chat_count_ = 0;
    double chat_reset_at_ = 0;
};

class World {
 public:
    /// The server must outlive the world. The world runs its characters' tools itself, so it needs no
    /// AgentServerOptions::invoke_on.
    World(AgentServer& server, WorldOptions options);
    /// Stops every character's session.
    ~World();

    World(const World&) = delete;
    World& operator=(const World&) = delete;

    /// Call this every frame. Everything the world does happens in here.
    void update();

    void add_place(const std::string& name, const Position& position, const std::string& description = {},
                   double radius = 22);
    void add_thing(const std::string& id, ThingOptions options);

    /// Add a human player. `position` returns an empty optional while they have no body.
    void add_person(const std::string& name, std::function<std::optional<Position>()> position);
    void remove_person(const std::string& name);

    /// A human player started doing an activity of a thing. Characters near them notice, and a character
    /// doing the same shared activity is told they are doing it together.
    void start_person_activity(const std::string& name, const std::string& thing, const std::string& activity);
    void stop_person_activity(const std::string& name);

    /// Add a character and start its session. Blocks until the session is open, so call it while loading.
    /// The reference stays valid as long as the world.
    Character& add_character(CharacterOptions options);

    /// A human player said something. Without `to`, the closest character in talking range takes it.
    /// Returns how many heard it.
    int say(const std::string& speaker, const std::string& text, const std::string& to = {});

    /// Tell one character something happened, in plain words.
    void tell(const std::string& character, const std::string& text,
              const NoticeOptions& options = {.turn = true});

    /// Tell every character within range of a position that something happened. Without a position, everyone.
    void announce(const std::string& text, const std::optional<Position>& position = {},
                  std::optional<double> range = {});

    /// A human player hands an item to a character. False when there is no such character.
    bool give(const std::string& from, const std::string& character, const std::string& item);

    /// Start giving characters turns. Call it once, after adding the characters.
    void start();
    /// Stop giving turns. Sessions stay open until pause() or the server closes.
    void stop();
    /// Stop giving turns and close every character's session, in the background.
    /// The characters stay in the world. resume() opens new sessions.
    void pause();
    /// Start giving turns again. After pause(), each character first gets a new session.
    void resume();

    /// Listen for world events. The listener is removed when the subscription is destroyed.
    [[nodiscard]] Subscription on(WorldListener listener);

    /// The instructions every character gets about this world.
    std::string guide(const std::string& home = {}) const;

    std::optional<std::string> place_at(const Position& position) const;
    std::optional<Position> position_of(const std::string& name) const;
    /// Match a name the model wrote to someone in the world, ignoring case.
    std::optional<std::string> resolve(const std::string& name) const;

    /// nullptr when there is none.
    Character* character(const std::string& name) const;
    Thing* thing(const std::string& id) const;
    /// What a human player carries.
    std::vector<std::string> carried_by(const std::string& person) const;

    const WorldOptions& options() const { return options_; }
    /// Turns taken by every character.
    int turns_used() const { return turns_used_; }

    /// For tests. Game code passes an AgentServer.
    World(detail::WorldStart start, WorldOptions options);

 private:
    friend class Character;
    struct Listeners;
    struct Jobs;
    struct Timer {
        double at = 0;
        std::function<void()> run;
    };

    void warn(const std::string& message) const;
    void emit(const WorldEvent& event) const;
    void guarded(const std::function<void()>& run) const;
    void after(double seconds, std::function<void()> run);
    detail::Person* person(const std::string& name) const;
    bool human_near(const Position& position, double range) const;
    void check_together(Thing& thing);
    int speech(const std::string& speaker, const std::string& text, const std::string& to);
    void listen(Character& character);
    double random();
    bool spend();
    double idle_delay(const Character& character);
    void tick();
    void tick_character(Character& character, double at, double dt);
    void run_turn(Character& character);
    void play_turn(Character& character);
    void finish_turn(Character& character, const TurnOutcome& outcome);
    void back_off(Character& character, const std::string& message);
    void reopen(Character& character, std::function<void(bool)> then);

    WorldOptions options_;
    detail::WorldStart start_session_;
    std::shared_ptr<detail::WorldQueue> queue_;
    std::shared_ptr<Listeners> listeners_;
    std::unique_ptr<Jobs> jobs_;
    std::vector<Place> places_;
    std::vector<std::unique_ptr<Thing>> things_;
    std::vector<std::shared_ptr<detail::Person>> people_;
    std::vector<std::unique_ptr<Character>> characters_;
    std::vector<Timer> timers_;
    std::mt19937 rng_{std::random_device{}()};
    int turns_used_ = 0;
    bool updating_ = false;
    bool running_ = false;
    /// True after pause(), until resume() opens the sessions again.
    bool paused_ = false;
    double budget_ = 0;
    double budget_at_ = 0;
    double last_tick_ = 0;
    double next_tick_ = 0;
};

}  // namespace wsi
