#include "wsi/world.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <future>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace wsi {

std::vector<std::string> default_emotes() { return {"wave", "laugh", "cheer", "dance", "point", "shrug"}; }

namespace {

/// Turns in a row that may time out before the character gets a new session.
constexpr int kRestartAfterTimeouts = 3;
constexpr double kTickSeconds = 0.5;

const char* const kGuide[] = {
    "You are not an assistant. You are a person with your own life, moods, and plans. Stay in character at all times.",
    "",
    "How you act:",
    "- You act only through tools. To speak, call say. Keep a line to one or two short sentences, the way people talk.",
    "- Each turn shows why you are acting now, who is near you, and what you can use where you are.",
    "- You can speak and then act in the same turn, for example say and then go_to. When you agree to do something, do it in that same turn: say yes, then go_to or use.",
    "- go_to, approach and use take time. You are told when they finish. Do not repeat them while they are under way.",
    "- use walks you to the thing by itself. give walks you over to the person by itself.",
    "- Things marked shared can be done with other people at the same time. Doing them together is how friendships grow.",
    "- To do something with someone: invite them (you go and start it, they can join you), join what they are already doing, or follow them to walk along with them.",
    "- When you accept an invitation, say so, then do it in the same turn: use the thing they named, or follow them.",
    "- When you like someone and you are both free, you may invite them to do something you enjoy. Do not invite the same person again if they did not come.",
    "- A chat between neighbours is a few lines, then you both get on with your day. Do not answer a goodbye or a line that needs no answer.",
    "- If someone does not answer you, leave them be and get on with your day. Do not keep talking to a person who stays silent.",
    "- When someone speaks to you, answer them. When nothing needs doing, carry on with your day the way your story says, or call idle.",
    "- Do not repeat yourself. Check your recent events before you speak.",
    "- People you do not know are strangers. Treat people the way you feel about them.",
    "",
};

double now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

double distance(const Position& a, const Position& b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

/// The point `gap` away from `to`, on the side `from` is on.
Position next_to(const Position& to, const Position& from, double gap) {
    const double d = distance(to, from);
    if (d <= 0.1) return to;
    const auto at = [&](double a, double b) { return a + (b - a) / d * gap; };
    return {at(to.x, from.x), at(to.y, from.y), at(to.z, from.z)};
}

std::string trim(const std::string& text) {
    const char* const spaces = " \t\r\n\f\v";
    const auto first = text.find_first_not_of(spaces);
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(spaces) - first + 1);
}

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string spaced(std::string text) {
    std::replace(text.begin(), text.end(), '_', ' ');
    return text;
}

/// At most `limit` characters of UTF-8 text.
std::string clip(const std::string& text, std::size_t limit) {
    std::size_t characters = 0;
    std::size_t cut = text.size();
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) continue;
        if (characters == limit - 3) cut = i;
        ++characters;
    }
    return characters <= limit ? text : text.substr(0, cut) + "...";
}

std::string join(const std::vector<std::string>& parts, const std::string& separator) {
    std::string out;
    for (const auto& part : parts) {
        if (!out.empty()) out += separator;
        out += part;
    }
    return out;
}

std::string one_decimal(double value) {
    const long tenths = std::lround(value * 10);
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
}

/// 5 instead of 5.0, as the other SDKs send it.
Json number_json(double value) {
    if (std::floor(value) == value && std::abs(value) < 1e15) return static_cast<long long>(value);
    return value;
}

int whole(double value) { return static_cast<int>(std::floor(value)); }

template <typename T>
bool contains(const std::vector<T>& list, const T& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

bool take(std::vector<std::string>& list, const std::string& value) {
    const auto found = std::find(list.begin(), list.end(), value);
    if (found == list.end()) return false;
    list.erase(found);
    return true;
}

const Activity* activity_of(const Thing& thing, const std::string& name) {
    const auto found = thing.activities.find(name);
    return found == thing.activities.end() ? nullptr : &found->second;
}

std::string activity_text(const Thing& thing, const std::string& name) {
    const Activity* activity = activity_of(thing, name);
    return activity && !activity->status.empty() ? activity->status : spaced(name);
}

ArgSpec one_of(const std::string& name, const std::vector<std::string>& values) {
    return values.empty() ? string(name) : enumeration(name, values);
}

/// The message of the exception being handled.
std::string current_error() {
    try {
        throw;
    } catch (const std::exception& error) {
        return error.what();
    } catch (...) {
        return "unknown error";
    }
}

/// An AgentServer session.
class ServerSession : public detail::WorldSession {
 public:
    explicit ServerSession(AgentHandle handle) : handle_(std::move(handle)) {}

    void request_turn(std::function<void(const TurnOutcome&)> done) override { handle_.request_turn(std::move(done)); }
    bool is_busy() const override { return handle_.is_busy(); }
    void stop() override { handle_.stop(); }
    void observe(const std::string& text, const std::string& about) override { handle_.observe(text, about); }
    std::map<std::string, Relationship> relationships() const override { return handle_.relationships(); }
    Subscription on(EventListener listener) override { return handle_.on(std::move(listener)); }

 private:
    AgentHandle handle_;
};

void stop_quietly(const std::shared_ptr<detail::WorldSession>& session) {
    if (!session) return;
    try {
        session->stop();
    } catch (...) {
        // The session is being thrown away.
    }
}

}  // namespace

namespace detail {

/// Work other threads hand to the thread that calls update().
class WorldQueue {
 public:
    void post(std::function<void()> task) {
        std::lock_guard lock(mu_);
        if (!closed_) tasks_.push_back(std::move(task));
    }

    std::vector<std::function<void()>> take() {
        std::lock_guard lock(mu_);
        return std::exchange(tasks_, {});
    }

    void close() {
        // Destroyed after the lock is released: dropping a task may post again.
        std::vector<std::function<void()>> dropped;
        {
            std::lock_guard lock(mu_);
            closed_ = true;
            dropped.swap(tasks_);
        }
    }

 private:
    std::mutex mu_;
    bool closed_ = false;
    std::vector<std::function<void()>> tasks_;
};

}  // namespace detail

namespace {

/// Reports one move_to to the world. A body that drops its callback did not arrive.
class Arrival {
 public:
    Arrival(std::shared_ptr<detail::WorldQueue> queue, std::function<void(bool)> then)
        : queue_(std::move(queue)), then_(std::move(then)) {}
    ~Arrival() { settle(false); }
    Arrival(const Arrival&) = delete;
    Arrival& operator=(const Arrival&) = delete;

    void settle(bool reached) {
        if (settled_.exchange(true)) return;
        queue_->post([then = std::move(then_), reached] { then(reached); });
    }

 private:
    std::shared_ptr<detail::WorldQueue> queue_;
    std::function<void(bool)> then_;
    std::atomic<bool> settled_{false};
};

}  // namespace

struct World::Listeners {
    int next_id = 1;
    std::vector<std::pair<int, WorldListener>> list;
};

/// Opening and closing sessions waits for the platform, so it runs beside the game thread.
struct World::Jobs {
    std::vector<std::future<void>> running;

    void run(std::function<void()> job) {
        std::erase_if(running, [](const std::future<void>& one) {
            return one.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        running.push_back(std::async(std::launch::async, std::move(job)));
    }

    void wait() {
        for (auto& one : running) one.wait();
        running.clear();
    }
};

struct Character::Follow {
    int token = 0;
    std::string name;
    double until = 0;
    std::optional<std::string> last_place;
    std::optional<std::string> settled;
    double settled_at = 0;
};

// Character

Character::Character(World& world, CharacterOptions options)
    : carrying(std::move(options.carrying)),
      world_(world),
      name_(std::move(options.name)),
      body_(std::move(options.body)),
      wake_(now() + 2 + world.random() * 6) {
    for (const auto& [need, spec] : world.options_.needs) {
        needs[need] = spec.start ? *spec.start : 55 + std::floor(world.random() * 36);
    }
    std::string instructions = world.guide(options.home);
    if (!options.instructions.empty()) instructions += "\n\n" + options.instructions;
    start_.name = name_;
    start_.player_id = options.id;
    start_.instructions = std::move(instructions);
    start_.own_instructions = true;
    start_.memory = world.options_.memory;
    start_.max_actions = world.options_.max_actions;
    start_.subgoals = false;
    start_.invoke_on = [queue = world.queue_](std::function<void()> task) { queue->post(std::move(task)); };
    if (!options.goal.empty()) start_.goal = options.goal;
    build_tools(options.actions);
}

Character::~Character() = default;

/// The tools one character serves to the platform.
void Character::build_tools(const std::vector<CharacterAction>& custom) {
    const auto text = [](const Json& args, const char* name) { return args.at(name).get<std::string>(); };
    std::vector<std::string> places;
    for (const auto& place : world_.places_) places.push_back(place.name);

    player_.bind_dynamic("see", "Read what this character sees right now.", {}, [this](const Json&) { return view(); });
    player_.bind_dynamic(
        "say", "Say one or two short sentences out loud. Set to when you are talking to one person.",
        {described(string("text"), "What you say, in your own voice."),
         described(string("to"), "Name of the person you are talking to. Empty to talk to everyone near you.")},
        [=, this](const Json& args) { return do_say(text(args, "text"), text(args, "to")); });
    player_.bind_dynamic("go_to", "Walk to a place. You are told when you arrive.", {one_of("place", places)},
                         [=, this](const Json& args) { return do_go_to(text(args, "place")); });
    player_.bind_dynamic("approach", "Walk up to someone you can see, to talk or do something together.",
                         {string("person")},
                         [=, this](const Json& args) { return do_approach(text(args, "person")); });
    player_.bind_dynamic(
        "use",
        "Do an activity with a thing listed in things_here. You walk to it first. You are told when you finish.",
        {string("thing"), string("activity")},
        [=, this](const Json& args) { return do_use(text(args, "thing"), text(args, "activity")); });
    player_.bind_dynamic(
        "join",
        "Join a player in the shared activity they are doing right now (see what they are doing in people_nearby).",
        {string("person")}, [=, this](const Json& args) { return do_join(text(args, "person")); });
    player_.bind_dynamic(
        "follow",
        "Walk along with someone wherever they go, for a while. Use it when someone asks you to come with them. "
        "Any other movement stops it.",
        {string("person")}, [=, this](const Json& args) { return do_follow(text(args, "person")); });
    player_.bind_dynamic(
        "invite",
        "Invite a player to do a shared activity with you. You go and start it at once; they can join you there.",
        {string("person"), string("thing"), string("activity")}, [=, this](const Json& args) {
            return do_invite(text(args, "person"), text(args, "thing"), text(args, "activity"));
        });
    player_.bind_dynamic(
        "give", "Give something you are carrying to someone. If they are not next to you, you walk over first.",
        {string("item"), string("to")},
        [=, this](const Json& args) { return do_give(text(args, "item"), text(args, "to")); });
    player_.bind_dynamic("emote", "Show a feeling with your body.", {one_of("emote", body_->emotes())},
                         [=, this](const Json& args) { return do_emote(text(args, "emote")); });
    player_.bind_dynamic("idle", "Do nothing new for now and carry on as you are.", {},
                         [](const Json&) { return Json{{"ok", true}}; });
    for (const auto& action : custom) {
        player_.bind_dynamic(action.name, action.description, action.args,
                             [this, run = action.run](const Json& args) { return run(*this, args); });
    }
}

std::optional<std::string> Character::place() const { return world_.place_at(position()); }

void Character::set_status(std::optional<std::string> status) {
    status_ = std::move(status);
    use_body([this](Body& body) { body.set_status(status_); });
    world_.emit({.type = "status", .character = name_, .status = status_});
}

void Character::notice(const std::string& text, const NoticeOptions& options) {
    inbox_.push_back(text);
    if (inbox_.size() > 12) inbox_.erase(inbox_.begin());
    if (agent_) agent_->observe(text, options.about);
    if (options.urgent) {
        wake_in(0.2);
    } else if (options.turn) {
        // Nobody is watching a character far from every human, so its follow-up turns
        // (arrived, finished an activity) can wait.
        const auto& settings = world_.options_;
        const bool far = settings.far_delay > 0 && !world_.human_near(position(), settings.active_radius);
        wake_in(far ? settings.far_delay : 2.5);
    }
}

// A game's body may throw. That must not leave the character stuck halfway through an activity.
void Character::use_body(const std::function<void(Body&)>& call) {
    try {
        call(*body_);
    } catch (...) {
        world_.warn(name_ + ": body failed: " + current_error());
    }
}

void Character::wake_in(double seconds) {
    const double at = now() + seconds;
    if (!wake_ || at < *wake_) wake_ = at;
}

Relationship Character::feeling_for(const std::string& name) const {
    if (agent_) {
        const auto known = agent_->relationships();
        const auto found = known.find(lower(name));
        if (found != known.end()) return found->second;
    }
    return Relationship{.about = name, .affinity = 0, .label = "stranger", .note = {}};
}

/// Returns true when another character's line should get a reply.
bool Character::may_reply_to_character() {
    if (now() > chat_reset_at_) {
        chat_count_ = 0;
        chat_reset_at_ = now() + world_.options_.chat_pause;
    }
    return ++chat_count_ <= world_.options_.chat_replies;
}

Json Character::view() {
    const auto& settings = world_.options_;
    const Position here = position();
    const auto place = world_.place_at(here);

    std::vector<std::pair<int, Json>> nearby;
    const auto add = [&](const std::string& name, const char* who, const std::optional<Position>& at,
                         const std::optional<std::string>& doing) {
        if (!at) return;
        const double d = distance(*at, here);
        if (d > settings.sight) return;
        const int steps = whole(d + 0.5);
        Json seen{{"name", name}, {"who", who}, {"steps_away", steps}, {"can_hear_you", d <= settings.hearing}};
        if (doing) seen["doing"] = *doing;
        seen["you_feel"] = feeling_for(name).label;
        nearby.emplace_back(steps, std::move(seen));
    };
    for (const auto& other : world_.characters_) {
        if (other.get() != this) add(other->name_, "resident", other->position(), other->status_);
    }
    for (const auto& person : world_.people_) {
        std::optional<std::string> doing;
        if (person->thing) doing = activity_text(*person->thing, person->activity) + " at the " + person->thing->name;
        add(person->name, "player", person->position(), doing);
    }
    std::stable_sort(nearby.begin(), nearby.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    Json people = Json::array();
    for (auto& [steps, seen] : nearby) {
        (void)steps;
        if (people.size() < 8) people.push_back(std::move(seen));
    }

    Json things = Json::array();
    for (const auto& thing : world_.things_) {
        if (things.size() >= 12) break;
        if (!(place && thing->place == *place) && distance(thing->position, here) > 30) continue;
        std::vector<std::string> activities;
        for (const auto& [name, activity] : thing->activities) {
            activities.push_back(name + ": " + activity.description +
                                 (activity.needs.empty() ? "" : " (needs " + activity.needs + ")") +
                                 (activity.shared ? " (shared)" : ""));
        }
        std::sort(activities.begin(), activities.end());
        Json seen{{"thing", thing->id}, {"activities", activities}};
        if (!thing->used_by.empty() && thing->used_by != name_) seen["in_use_by"] = thing->used_by;
        things.push_back(std::move(seen));
    }

    Json you{{"at", place.value_or("outdoors, between places")}, {"doing", status_.value_or("nothing in particular")}};
    for (const auto& [need, value] : needs) you["needs"][need] = whole(value);
    if (!carrying.empty()) you["carrying"] = carrying;

    Json seen = Json::object();
    if (settings.clock) seen["time"] = settings.clock();
    seen["why_you_are_acting_now"] =
        inbox_.empty() ? std::vector<std::string>{"Nothing new has happened. Carry on with your day."} : inbox_;
    seen["you"] = std::move(you);
    seen["people_nearby"] = std::move(people);
    seen["things_here"] = std::move(things);
    inbox_.clear();
    return seen;
}

/// Stop whatever the body is doing so a new movement can start.
int Character::interrupt() {
    ++task_;
    end_doing();
    end_following();
    body_->stop();
    return task_;
}

void Character::end_doing() {
    if (doing_ && doing_->thing->used_by == name_) doing_->thing->used_by.clear();
    doing_.reset();
    together_.clear();
}

void Character::end_following() {
    if (following_.empty()) return;
    const std::string person = std::exchange(following_, {});
    world_.emit({.type = "follow", .character = name_, .person = person, .on = false});
}

void Character::move(const Position& goal, std::function<void(bool)> then) {
    auto arrival = std::make_shared<Arrival>(world_.queue_, std::move(then));
    use_body([&](Body& body) { body.move_to(goal, [arrival](bool reached) { arrival->settle(reached); }); });
}

void Character::walk(int token, const Position& goal, const std::string& status, std::function<void(bool)> then) {
    set_status(status);
    move(goal, [this, token, then = std::move(then)](bool reached) {
        if (task_ == token) {
            set_status({});
        } else {
            reached = false;
        }
        then(reached);
    });
}

/// Someone this character can see, and where they are. Throws a reason the model can read.
std::pair<std::string, Position> Character::find(const std::string& person) const {
    const auto name = world_.resolve(person);
    const auto at = name ? world_.position_of(*name) : std::nullopt;
    if (!at || *name == name_) throw std::runtime_error("you cannot see anyone called " + person);
    if (distance(*at, position()) > world_.options_.sight) throw std::runtime_error(*name + " is too far away to see");
    return {*name, *at};
}

/// Start walking over to someone.
void Character::walk_over(const Position& at, const std::string& status, std::function<void(bool)> then) {
    walk(interrupt(), next_to(at, position(), 4), status, std::move(then));
}

Json Character::do_say(const std::string& raw, const std::string& to) {
    std::string text = clip(trim(raw), 240);
    if (text.empty()) throw std::runtime_error("say needs some text");
    const auto target = world_.resolve(to);
    const auto shown = body_->say(text, target ? world_.position_of(*target) : std::nullopt);
    if (shown && !shown->empty()) text = *shown;
    Json said{{"said", text}};
    if (world_.speech(name_, text, target.value_or("")) == 0) said["note"] = "Nobody was close enough to hear you.";
    return said;
}

Json Character::do_go_to(const std::string& name) {
    const auto& places = world_.places_;
    const auto found = std::find_if(places.begin(), places.end(), [&](const Place& one) { return one.name == name; });
    if (found == places.end()) throw std::runtime_error("no such place: " + name);
    if (place() == name && !status_) throw std::runtime_error("you are already at " + name);
    const int token = interrupt();
    walk(token, found->position, "walking to " + name, [this, token, name](bool reached) {
        if (reached) {
            notice("You arrived at " + name + ".", {.turn = true});
        } else if (task_ == token) {
            notice("You could not get to " + name + ".", {.turn = true});
        }
    });
    return Json{{"walking_to", name}};
}

Json Character::do_approach(const std::string& person) {
    const auto [name, at] = find(person);
    if (distance(at, position()) <= 7) return Json{{"note", "You are already next to " + name + "."}};
    walk_over(at, "walking over to " + name, [this, name = name](bool reached) {
        if (reached) notice("You walked up to " + name + ".", {.turn = true});
    });
    return Json{{"walking_to", name}};
}

Json Character::do_use(const std::string& id, const std::string& name) {
    Thing* thing = world_.thing(id);
    if (!thing) throw std::runtime_error("there is no thing called " + id);
    const Activity* activity = activity_of(*thing, name);
    if (!activity) {
        std::vector<std::string> names;
        for (const auto& [known, unused] : thing->activities) names.push_back(known);
        throw std::runtime_error(id + " has no activity " + name + ". It has: " + join(names, ", "));
    }
    if (!activity->shared && !thing->used_by.empty() && thing->used_by != name_) {
        throw std::runtime_error(thing->used_by + " is using " + id + " right now");
    }
    if (!activity->needs.empty() && !contains(carrying, activity->needs)) {
        throw std::runtime_error("you need " + activity->needs + " to do that");
    }
    const int token = interrupt();
    if (!activity->shared) thing->used_by = name_;
    doing_ = Doing{thing, name, false};
    if (distance(thing->position, position()) > 6) {
        walk(token, thing->position, "walking to " + thing->name, [this, token, thing, name](bool reached) {
            if (reached) {
                begin(token, *thing, name);
            } else if (task_ == token) {
                end_doing();
                notice("You could not reach " + thing->id + ".", {.turn = true});
            }
        });
    } else {
        begin(token, *thing, name);
    }
    return Json{{"started", name}, {"takes_seconds", number_json(activity->seconds)}};
}

/// The character is at the thing and does the activity.
void Character::begin(int token, Thing& thing, const std::string& name) {
    const Activity& activity = thing.activities.at(name);
    use_body([&](Body& body) { body.face(thing.position); });
    set_status(activity_text(thing, name));
    if (!activity.emote.empty()) use_body([&](Body& body) { body.emote(activity.emote, activity.seconds); });
    if (doing_) doing_->started = true;
    world_.check_together(thing);
    world_.after(activity.seconds, [this, token, &thing, name] { finish(token, thing, name); });
}

/// The activity is over. Tell the character how it went.
void Character::finish(int token, Thing& thing, const std::string& name) {
    if (task_ != token) return;
    const Activity& activity = thing.activities.at(name);
    std::vector<std::string> companions;
    for (const auto& person : world_.people_) {
        if (person->thing == &thing && person->activity == name) companions.push_back(person->name);
    }
    std::sort(companions.begin(), companions.end());
    end_doing();
    set_status({});
    std::vector<std::string> outcome;
    if (!activity.needs.empty()) take(carrying, activity.needs);
    for (const auto& [need, change] : activity.effects) {
        const auto current = needs.find(need);
        if (current == needs.end()) continue;
        current->second = std::clamp(current->second + change, 0.0, 100.0);
        outcome.push_back(need + " is now " + std::to_string(whole(current->second)));
    }
    if (!activity.gives.empty()) {
        carrying.push_back(activity.gives);
        outcome.push_back("you now carry " + activity.gives);
    }
    if (activity.done) {
        try {
            activity.done(*this, thing);
        } catch (...) {
            world_.warn(thing.id + " " + name + ": done failed: " + current_error());
        }
    }
    const bool together = activity.shared && !companions.empty();
    notice("You finished: " + spaced(name) + " at " + thing.name +
               (together ? ", together with " + join(companions, " and ") : "") +
               (outcome.empty() ? "" : " (" + join(outcome, ", ") + ")") + ".",
           {.about = companions.empty() ? "" : companions.front(), .turn = true});
}

Json Character::do_join(const std::string& who) {
    const auto name = world_.resolve(who);
    const detail::Person* other = name ? world_.person(*name) : nullptr;
    if (!other) throw std::runtime_error("you cannot see anyone called " + who);
    find(*name);
    if (!other->thing) throw std::runtime_error(*name + " is not doing anything you can join");
    const Activity* activity = activity_of(*other->thing, other->activity);
    if (!activity || !activity->shared) {
        throw std::runtime_error(*name + " is doing something only one person can do");
    }
    Json started = do_use(other->thing->id, std::string(other->activity));
    started["with"] = *name;
    return started;
}

Json Character::do_invite(const std::string& who, const std::string& id, const std::string& name) {
    const auto guest = world_.resolve(who);
    if (!guest || !world_.person(*guest)) throw std::runtime_error("you cannot see a player called " + who);
    const Thing* thing = world_.thing(id);
    const Activity* activity = thing ? activity_of(*thing, name) : nullptr;
    if (!activity) throw std::runtime_error("there is no activity " + name + " at " + id);
    if (!activity->shared) throw std::runtime_error(name + " is not something you can do together");
    Json started = do_use(id, name);
    world_.emit({.type = "invite",
                 .from = name_,
                 .to = *guest,
                 .text = activity_text(*thing, name),
                 .thing = id,
                 .activity = name,
                 .place = thing->place});
    started["invited"] = *guest;
    return started;
}

Json Character::do_follow(const std::string& person) {
    const auto [name, at] = find(person);
    auto follow = std::make_shared<Follow>();
    follow->token = interrupt();
    follow->name = name;
    follow->last_place = world_.place_at(at);
    follow->until = now() + world_.options_.follow_seconds;
    following_ = name;
    set_status("walking with " + name);
    world_.emit({.type = "follow", .character = name_, .person = name, .on = true});
    follow_step(follow);
    return Json{{"following", name}, {"for_seconds", number_json(world_.options_.follow_seconds)}};
}

/// One round of keeping up with someone.
void Character::follow_step(const std::shared_ptr<Follow>& follow) {
    if (task_ != follow->token) return;
    const auto goal = world_.position_of(follow->name);
    if (!goal || now() >= follow->until) return follow_ended(follow, false);
    const Position here = position();
    const double gap = distance(*goal, here);
    if (gap > world_.options_.sight * 1.5) return follow_ended(follow, true);
    const auto next = [this, follow, goal = *goal, gap] { follow_moved(follow, goal, gap); };
    if (gap > 7) {
        const Position target = next_to(*goal, here, 4);
        bool walking = false;
        if (gap < 40) use_body([&](Body& body) { walking = body.walk_toward(target); });
        if (!walking) {
            move(target, [this, next](bool reached) {
                if (reached) {
                    next();
                } else {
                    world_.after(0.4, next);
                }
            });
            return;
        }
    }
    world_.after(0.4, next);
}

/// Tell the follower once they have arrived somewhere together.
void Character::follow_moved(const std::shared_ptr<Follow>& follow, const Position& goal, double gap) {
    if (task_ != follow->token) return;
    const auto place = world_.place_at(goal);
    if (place && place != follow->last_place && gap <= 12) {
        if (follow->settled != place) {
            follow->settled = place;
            follow->settled_at = now();
        } else if (now() - follow->settled_at > 2) {
            follow->last_place = place;
            notice("You and " + follow->name + " arrived at " + *place + " together.",
                   {.about = follow->name, .turn = true});
        }
    }
    follow_step(follow);
}

void Character::follow_ended(const std::shared_ptr<Follow>& follow, bool lost) {
    set_status({});
    end_following();
    notice((lost ? "You lost sight of " : "You stopped walking with ") + follow->name + ".",
           {.about = follow->name, .turn = true});
}

Json Character::do_give(const std::string& item, const std::string& to) {
    if (!contains(carrying, item)) throw std::runtime_error("you are not carrying " + item);
    const auto [name, at] = find(to);
    if (distance(at, position()) <= 12) {
        hand_over(item, name);
        return Json{{"gave", item}, {"to", name}};
    }
    walk_over(at, "taking " + item + " to " + name, [this, item, name = name](bool reached) {
        if (!reached) return;
        notice(hand_over(item, name) ? "You walked over and gave " + item + " to " + name + "."
                                     : "You walked over but could not give " + item + " to " + name + ".",
               {.about = name, .turn = true});
    });
    return Json{{"walking_to", name}, {"will_give", item}};
}

bool Character::hand_over(const std::string& item, const std::string& name) {
    const auto at = world_.position_of(name);
    if (!at || distance(*at, position()) > 12 || !take(carrying, item)) return false;
    if (Character* other = world_.character(name)) {
        other->carrying.push_back(item);
        other->notice(name_ + " gave you " + item + ".", {.about = name_, .urgent = true});
    } else if (auto* person = world_.person(name)) {
        person->carrying.push_back(item);
    }
    world_.emit({.type = "give", .from = name_, .to = name, .item = item});
    return true;
}

Json Character::do_emote(const std::string& name) {
    const auto emotes = body_->emotes();
    if (!contains(emotes, name)) throw std::runtime_error("no such emote. Choose one of: " + join(emotes, ", "));
    use_body([&](Body& body) { body.emote(name, {}); });
    world_.emit({.type = "emote", .character = name_, .emote = name});
    return Json{{"did", name}};
}

// World

World::World(AgentServer& server, WorldOptions options)
    : World(
          [&server](Player& player, const StartOptions& start) -> std::shared_ptr<detail::WorldSession> {
              return std::make_shared<ServerSession>(server.start(player, start));
          },
          std::move(options)) {}

World::World(detail::WorldStart start, WorldOptions options)
    : options_(std::move(options)),
      start_session_(std::move(start)),
      queue_(std::make_shared<detail::WorldQueue>()),
      listeners_(std::make_shared<Listeners>()),
      jobs_(std::make_unique<Jobs>()) {}

World::~World() {
    stop();
    jobs_->wait();
    // Once a session is stopped, nothing calls its character's tools.
    for (const auto& character : characters_) {
        stop_quietly(character->agent_);
        stop_quietly(character->opened_);
    }
    queue_->close();
}

void World::warn(const std::string& message) const {
    if (!options_.warn) return;
    try {
        options_.warn(message);
    } catch (...) {
        // There is nowhere left to report this.
    }
}

Subscription World::on(WorldListener listener) {
    const int id = listeners_->next_id++;
    listeners_->list.emplace_back(id, std::move(listener));
    return Subscription([weak = std::weak_ptr<Listeners>(listeners_), id] {
        const auto listeners = weak.lock();
        if (listeners) std::erase_if(listeners->list, [&](const auto& item) { return item.first == id; });
    });
}

void World::emit(const WorldEvent& event) const {
    const auto listeners = listeners_->list;
    for (const auto& [id, listener] : listeners) {
        (void)id;
        try {
            listener(event);
        } catch (...) {
            warn("world listener failed: " + current_error());
        }
    }
}

void World::guarded(const std::function<void()>& run) const {
    try {
        run();
    } catch (...) {
        warn("world update failed: " + current_error());
    }
}

void World::after(double seconds, std::function<void()> run) { timers_.push_back({now() + seconds, std::move(run)}); }

void World::update() {
    // A listener or a body may call update(). The outer call finishes the work.
    if (updating_) return;
    updating_ = true;
    for (const auto& task : queue_->take()) guarded(task);
    const double at = now();
    std::vector<Timer> due;
    for (auto& timer : timers_) {
        if (timer.at <= at) due.push_back(std::move(timer));
    }
    std::erase_if(timers_, [&](const Timer& timer) { return timer.at <= at; });
    std::stable_sort(due.begin(), due.end(), [](const Timer& a, const Timer& b) { return a.at < b.at; });
    for (const auto& timer : due) guarded(timer.run);
    if (running_ && at >= next_tick_) {
        next_tick_ = at + kTickSeconds;
        guarded([this] { tick(); });
    }
    updating_ = false;
}

void World::add_place(const std::string& name, const Position& position, const std::string& description,
                      double radius) {
    for (const auto& place : places_) {
        if (place.name == name) throw std::runtime_error("place already exists: " + name);
    }
    places_.push_back(Place{name, position, description, radius});
}

void World::add_thing(const std::string& id, ThingOptions options) {
    if (thing(id)) throw std::runtime_error("thing already exists: " + id);
    things_.push_back(std::make_unique<Thing>(Thing{id, options.name.empty() ? spaced(id) : std::move(options.name),
                                                    std::move(options.place), options.position,
                                                    std::move(options.activities), {}}));
}

void World::add_person(const std::string& name, std::function<std::optional<Position>()> position) {
    auto added = std::make_shared<detail::Person>();
    added->name = name;
    added->position = std::move(position);
    for (auto& existing : people_) {
        if (existing->name == name) {
            existing = std::move(added);
            return;
        }
    }
    people_.push_back(std::move(added));
}

void World::remove_person(const std::string& name) {
    stop_person_activity(name);
    std::erase_if(people_, [&](const auto& person) { return person->name == name; });
}

void World::start_person_activity(const std::string& name, const std::string& id, const std::string& activity) {
    detail::Person* who = person(name);
    if (!who) return;
    Thing* doing = thing(id);
    if (!doing) throw std::runtime_error("there is no thing called " + id);
    if (!activity_of(*doing, activity)) throw std::runtime_error(id + " has no activity " + activity);
    if (who->thing == doing && who->activity == activity) return;
    for (const auto& character : characters_) character->together_.erase(name);
    who->thing = doing;
    who->activity = activity;
    if (const auto at = who->position()) {
        for (const auto& character : characters_) {
            const auto& own = character->doing_;
            const bool same = own && own->thing == doing && own->activity == activity;
            if (same || distance(character->position(), *at) > options_.hearing) continue;
            // A free character gets a turn, so it can join in. A busy one sees it in its next view.
            character->notice(name + " started " + activity_text(*doing, activity) + " at the " + doing->name + ".",
                              {.about = name, .turn = !character->status_});
        }
    }
    check_together(*doing);
}

void World::stop_person_activity(const std::string& name) {
    detail::Person* who = person(name);
    if (!who || !who->thing) return;
    for (const auto& character : characters_) character->together_.erase(name);
    who->thing = nullptr;
    who->activity.clear();
}

/// Tell characters who is doing the same shared activity with them. Each pair is told once per activity.
void World::check_together(Thing& thing) {
    for (std::size_t i = 0; i < characters_.size(); ++i) {
        Character& character = *characters_[i];
        // Listeners may add and remove people.
        const auto people = people_;
        for (const auto& person : people) {
            const auto doing = character.doing_;
            if (!doing || !doing->started || doing->thing != &thing) break;
            if (!thing.activities.at(doing->activity).shared) break;
            if (person->thing != &thing || person->activity != doing->activity) continue;
            if (!character.together_.insert(person->name).second) continue;
            character.notice("You and " + person->name + " are " + activity_text(thing, doing->activity) +
                                 " together at the " + thing.name + ".",
                             {.about = person->name, .turn = true});
            emit({.type = "together",
                  .character = character.name_,
                  .person = person->name,
                  .thing = thing.id,
                  .activity = doing->activity});
        }
    }
}

std::optional<std::string> World::place_at(const Position& position) const {
    std::optional<std::string> best;
    double best_distance = std::numeric_limits<double>::infinity();
    for (const auto& place : places_) {
        const double d = distance(place.position, position);
        if (d <= place.radius && d < best_distance) {
            best = place.name;
            best_distance = d;
        }
    }
    return best;
}

std::optional<Position> World::position_of(const std::string& name) const {
    if (const Character* found = character(name)) return found->position();
    const detail::Person* found = person(name);
    return found ? found->position() : std::nullopt;
}

std::optional<std::string> World::resolve(const std::string& name) const {
    const std::string wanted = lower(trim(name));
    if (wanted.empty()) return std::nullopt;
    for (const auto& character : characters_) {
        if (lower(character->name_) == wanted) return character->name_;
    }
    for (const auto& person : people_) {
        if (lower(person->name) == wanted) return person->name;
    }
    return std::nullopt;
}

Character* World::character(const std::string& name) const {
    for (const auto& character : characters_) {
        if (character->name_ == name) return character.get();
    }
    return nullptr;
}

Thing* World::thing(const std::string& id) const {
    for (const auto& thing : things_) {
        if (thing->id == id) return thing.get();
    }
    return nullptr;
}

detail::Person* World::person(const std::string& name) const {
    for (const auto& person : people_) {
        if (person->name == name) return person.get();
    }
    return nullptr;
}

std::vector<std::string> World::carried_by(const std::string& name) const {
    const detail::Person* found = person(name);
    return found ? found->carrying : std::vector<std::string>{};
}

bool World::human_near(const Position& position, double range) const {
    return std::any_of(people_.begin(), people_.end(), [&](const auto& person) {
        const auto at = person->position();
        return at && distance(*at, position) <= range;
    });
}

std::string World::guide(const std::string& home) const {
    std::string text = "You are a character who lives in " + options_.name + ". " + options_.about + "\n";
    for (const char* line : kGuide) text += std::string(line) + "\n";
    text += "Places:";
    for (const auto& place : places_) {
        text += "\n- " + place.name + (place.description.empty() ? "" : ": " + place.description) +
                (place.name == home ? " (your home)" : "");
    }
    if (!options_.needs.empty()) {
        text +=
            "\n\nYour needs run from 0 (desperate) to 100 (satisfied) and fall over time. "
            "Look after them with the things around you.";
    }
    if (!options_.rules.empty()) text += "\n\n" + options_.rules;
    return text;
}

Character& World::add_character(CharacterOptions options) {
    if (character(options.name)) throw std::runtime_error("character already exists: " + options.name);
    if (!options.body) throw std::runtime_error("character needs a body: " + options.name);
    characters_.push_back(std::unique_ptr<Character>(new Character(*this, std::move(options))));
    Character& added = *characters_.back();
    try {
        added.agent_ = start_session_(added.player_, added.start_);
    } catch (...) {
        std::erase_if(characters_, [&](const auto& one) { return one.get() == &added; });
        throw;
    }
    listen(added);
    return added;
}

/// Pass on what the platform reports about a character. Those events arrive on SDK threads.
void World::listen(Character& character) {
    character.events_ = character.agent_->on([this, queue = queue_, &character](const AgentEvent& event) {
        if (event.type != "relationship" && event.type != "memory" && event.type != "action") return;
        queue->post([this, &character, event] {
            WorldEvent out{.type = event.type, .character = character.name_};
            const std::string about = event.about.value_or("");
            if (event.type == "relationship") {
                out.about = resolve(about).value_or(about);
                out.affinity = event.affinity.value_or(0);
                out.label = event.label.value_or("");
                out.change = event.change.value_or(0);
                out.because = event.because.value_or("");
            } else if (event.type == "memory") {
                out.about = about;
                out.note = event.note.value_or("");
            } else {
                out.action = event.action.value_or("");
                out.args = event.args.value_or(Json::object());
            }
            emit(out);
        });
    });
}

/// Carry a spoken line to everyone who can hear it. Returns how many heard it.
int World::speech(const std::string& speaker, const std::string& text, const std::string& to) {
    const auto from = position_of(speaker);
    if (!from) return 0;
    const bool speaker_is_character = character(speaker) != nullptr;
    int heard = 0;
    for (const auto& person : people_) {
        const auto at = person->position();
        if (person->name != speaker && at && distance(*at, *from) <= options_.hearing) ++heard;
    }
    // A line with no addressee is taken by the closest character in talking range.
    std::string addressee = to;
    if (to.empty()) {
        double closest = 16;
        for (const auto& other : characters_) {
            const double d = distance(other->position(), *from);
            if (other->name_ != speaker && d < closest) {
                addressee = other->name_;
                closest = d;
            }
        }
    }
    for (const auto& other : characters_) {
        if (other->name_ == speaker || distance(other->position(), *from) > options_.hearing) continue;
        ++heard;
        const bool addressed = addressee == other->name_;
        const std::string said = addressed ? " said to you: \"" : to.empty() ? " said: \"" : " said to " + to + ": \"";
        // Two characters talking stop after a few exchanges, so a chat cannot run forever.
        const bool turn = addressed && (!speaker_is_character || other->may_reply_to_character());
        if (addressed && !other->status_) other->use_body([&](Body& body) { body.face(*from); });
        // A human gets an answer at once; a neighbour waits a breath.
        other->notice(speaker + said + text + "\"",
                      {.about = speaker, .turn = turn, .urgent = turn && !speaker_is_character});
    }
    emit({.type = "speech", .speaker = speaker, .to = to, .text = text});
    return heard;
}

int World::say(const std::string& speaker, const std::string& text, const std::string& to) {
    const std::string line = clip(trim(text), 300);
    if (line.empty() || !person(speaker)) return 0;
    return speech(speaker, line, resolve(to).value_or(""));
}

void World::tell(const std::string& name, const std::string& text, const NoticeOptions& options) {
    if (Character* found = character(name)) found->notice(text, options);
}

void World::announce(const std::string& text, const std::optional<Position>& position, std::optional<double> range) {
    for (const auto& character : characters_) {
        if (!position || distance(character->position(), *position) <= range.value_or(options_.sight)) {
            character->notice(text, {.turn = true});
        }
    }
}

bool World::give(const std::string& from, const std::string& name, const std::string& item) {
    Character* found = character(name);
    if (!found) return false;
    found->carrying.push_back(item);
    found->notice(from + " gave you " + item + ".", {.about = from, .urgent = true});
    emit({.type = "give", .from = from, .to = name, .item = item});
    return true;
}

double World::random() { return std::uniform_real_distribution<double>(0, 1)(rng_); }

bool World::spend() {
    const double at = now();
    budget_ = std::min(options_.turns_per_minute, budget_ + (at - budget_at_) * options_.turns_per_minute / 60);
    budget_at_ = at;
    if (budget_ < 1) return false;
    budget_ -= 1;
    return true;
}

double World::idle_delay(const Character& character) {
    const double delay = options_.idle_seconds * (0.75 + random() * 0.5);
    return human_near(character.position(), options_.active_radius) ? delay : delay * options_.far_slowdown;
}

void World::tick() {
    const double at = now();
    const double dt = at - last_tick_;
    last_tick_ = at;
    // An empty world spends nothing: no needs falling, no turns.
    if (options_.pause_when_empty && people_.empty()) return;
    for (std::size_t i = 0; i < characters_.size(); ++i) tick_character(*characters_[i], at, dt);
}

void World::tick_character(Character& character, double at, double dt) {
    if (!character.agent_) return;
    // Needs fall over time. A need that gets low is worth a turn.
    for (const auto& [need, spec] : options_.needs) {
        double& value = character.needs[need];
        value = std::max(0.0, value - spec.per_minute * dt / 60);
        if (value < 25 && character.need_warned_.insert(need).second) {
            character.notice("Your " + need + " is getting low (" + std::to_string(whole(value)) + ").",
                             {.turn = true});
        } else if (value > 50) {
            character.need_warned_.erase(need);
        }
    }
    // Notice a human who walks up.
    if (options_.greet_distance > 0) {
        const Position here = character.position();
        for (const auto& person : people_) {
            const auto where = person->position();
            if (!where || distance(*where, here) > options_.greet_distance) continue;
            const auto last = character.greeted_.find(person->name);
            const bool fresh = last == character.greeted_.end() || at - last->second > 150;
            character.greeted_[person->name] = at;
            if (fresh) character.notice(person->name + " walked up to you.", {.about = person->name, .turn = true});
        }
    }
    // A character that is walking or busy gets no idle turns, only turns for things that happened.
    if (!character.wake_ || at < *character.wake_ || character.busy_) return;
    if (!character.needs_session_ && character.agent_->is_busy()) return;
    if (character.status_ && character.inbox_.empty()) {
        character.wake_ = at + 5;
    } else if (spend()) {
        run_turn(character);
    }
}

void World::run_turn(Character& character) {
    character.wake_.reset();
    character.busy_ = true;
    if (!character.needs_session_) return play_turn(character);
    reopen(character, [this, &character](bool open) {
        if (!open) {
            character.busy_ = false;
            return;
        }
        emit({.type = "restarted", .character = character.name_});
        play_turn(character);
    });
}

void World::play_turn(Character& character) {
    emit({.type = "thinking", .character = character.name_, .on = true});
    character.agent_->request_turn([this, &character](const TurnOutcome& outcome) { finish_turn(character, outcome); });
}

void World::finish_turn(Character& character, const TurnOutcome& outcome) {
    character.busy_ = false;
    ++character.turns;
    ++turns_used_;
    emit({.type = "thinking", .character = character.name_, .on = false});
    if (outcome.ok()) {
        character.failures_ = 0;
        character.timeouts_ = 0;
        character.tokens += outcome.result->usage.prompt_tokens + outcome.result->usage.completion_tokens;
        emit({.type = "turn", .character = character.name_, .ok = true, .result = outcome.result});
        character.wake_in(character.inbox_.empty() ? idle_delay(character) : 1);
        return;
    }
    // pause() closed the session under this turn.
    if (paused_) return;
    std::string message;
    bool ended = false;
    bool lost = false;
    bool timed_out = false;
    try {
        std::rethrow_exception(outcome.error);
    } catch (const SessionEndedError& error) {
        ended = true;
        message = error.what();
    } catch (const ConnectionLostError& error) {
        lost = true;
        message = error.what();
    } catch (const TurnTimeoutError& error) {
        timed_out = true;
        message = error.what();
    } catch (...) {
        message = current_error();
    }
    emit({.type = "turn", .character = character.name_, .ok = false, .error = message});
    if (lost) {
        warn("stopped giving turns: " + message);
        stop();
        return;
    }
    character.timeouts_ = timed_out ? character.timeouts_ + 1 : 0;
    // A session the platform ended, or one that keeps timing out (an older platform does not say when a
    // session ends), is replaced.
    if (ended || character.timeouts_ >= kRestartAfterTimeouts) {
        warn(character.name_ + ": starting a new session: " + message);
        character.needs_session_ = true;
        character.wake_in(1);
        return;
    }
    back_off(character, "turn failed: " + message);
}

// Most failures are a vendor hiccup, so retry soon, and wait longer when they repeat.
void World::back_off(Character& character, const std::string& message) {
    ++character.failures_;
    const double wait = std::min(options_.retry_seconds * std::pow(3, character.failures_ - 1),
                                 std::max(options_.idle_seconds, options_.retry_seconds));
    warn(character.name_ + " " + message + " (" + std::to_string(character.failures_) + " in a row), retrying in " +
         one_decimal(wait) + "s");
    character.wake_in(wait);
}

/// Open a new session for a character without blocking. When that fails, its next turn tries again.
void World::reopen(Character& character, std::function<void(bool)> then) {
    if (paused_) return then(false);
    jobs_->run([this, &character, old = character.agent_, then = std::move(then)] {
        std::string error;
        stop_quietly(old);
        try {
            character.opened_ = start_session_(character.player_, character.start_);
        } catch (...) {
            error = current_error();
        }
        queue_->post([this, &character, then, error] {
            if (!character.opened_) {
                back_off(character, "new session failed: " + error);
                return then(false);
            }
            character.agent_ = std::exchange(character.opened_, nullptr);
            // pause() came while the session was opening.
            if (paused_) {
                jobs_->run([agent = character.agent_] { stop_quietly(agent); });
                return then(false);
            }
            listen(character);
            character.needs_session_ = false;
            character.failures_ = 0;
            character.timeouts_ = 0;
            then(true);
        });
    });
}

void World::start() {
    if (running_) return;
    running_ = true;
    budget_ = std::min(options_.turns_per_minute, 6.0);
    budget_at_ = last_tick_ = now();
    next_tick_ = budget_at_ + kTickSeconds;
}

void World::stop() { running_ = false; }

void World::pause() {
    stop();
    if (paused_) return;
    paused_ = true;
    for (const auto& character : characters_) {
        character->needs_session_ = true;
        jobs_->run([agent = character->agent_] { stop_quietly(agent); });
    }
}

void World::resume() {
    if (paused_) {
        paused_ = false;
        for (const auto& character : characters_) {
            if (!character->needs_session_ || character->busy_) continue;
            character->busy_ = true;
            reopen(*character, [one = character.get()](bool) { one->busy_ = false; });
        }
    }
    start();
}

}  // namespace wsi
