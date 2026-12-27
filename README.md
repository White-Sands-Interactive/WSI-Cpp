# WSI Agent Player for C++

The library starts a remote game agent from a player class. The game calls `start` and `turn`. The SDK publishes that class as tools. The model runs on the platform, so the game process never holds the model key.

This is the C++ port of [`@whitesands/agent-player`](https://github.com/White-Sands-Interactive/WSI-Node), `whitesands.agent_player`, `WhiteSands.AgentPlayer`, and the Luau SDK. All five speak protocol version 1.

The library also provides:

- A player class turned into tools, with argument schemas taken from the method signature.
- One action per turn, and one retry when that action throws.
- An offline loop for tests, with no socket and no platform key.
- A local SQLite log of what each character has already called.

## Build

C++20, CMake 3.16 or newer, OpenSSL, and SQLite. macOS and Linux. The platform connection is a POSIX WebSocket client.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

`FetchContent` downloads nlohmann/json 3.11.3. Headers install from `include/wsi`. Link the `wsi_agent_player` target, or the installed archive, and also link Threads, SQLite, and OpenSSL.

## Usage

Set the platform key, then start one agent per character. The key belongs to the game. Each `start()` also names the character with `player_id`, the UUID copied from the Players page of the web app. `turn()` grants that character one chance to act and returns what they did. It blocks the calling thread.

```sh
export WSI_PLATFORM_KEY=pk_...
```

The SDK connects to `wss://api.whitesandsint.com`. To use another platform, set `AgentServerOptions::platform_url` in code. The address is not read from the environment or from the command line.

```cpp
#include "wsi/agent_player.hpp"

wsi::AgentServer agents;
auto ada = agents.start(villager, wsi::StartOptions{
    .goal = "Stand on the tree and chop it",
    .player_id = "3f6c2d1e-8b7a-4c5d-9e0f-1a2b3c4d5e6f",
});

wsi::TurnResult result = ada.turn();
// result.action, result.args, result.result, result.attempts, result.usage
```

`AgentServerOptions{.platform_key = "pk_..."}` overrides `WSI_PLATFORM_KEY`.

### The player class

C++ has no runtime method list, so each action is registered in the constructor with `bind` and `bind_see`. That list is what the other SDKs build by reflecting public methods. `see` is required. It returns the JSON the model reads at the start of the turn. Names that start with `_`, and `wait` (the SDK provides that tool), cannot be published.

Throw to refuse an action. The platform asks the model once more. A second failure throws `TurnFailedError` from `turn()`.

```cpp
class Villager : public wsi::Player {
 public:
    Villager(Forest& world, std::string name) : world_(world), name_(std::move(name)) {
        bind_see(&Villager::see);
        bind(&Villager::move, "move", "Step by dx and dy. Stay inside the map.", wsi::names("dx", "dy"));
        bind(&Villager::chop, "chop", "Chop the tree on your tile.");
    }

    wsi::Json see() {
        return wsi::Json{{"x", x_}, {"y", y_}, {"wood", wood_}};
    }

    wsi::Json move(int dx, int dy) {
        const int next_x = x_ + dx;
        const int next_y = y_ + dy;
        if (!world_.in_bounds(next_x, next_y)) {
            throw std::runtime_error("Cannot move to " + std::to_string(next_x) + "," + std::to_string(next_y));
        }
        x_ = next_x;
        y_ = next_y;
        return wsi::Json{{"x", x_}, {"y", y_}};
    }

    wsi::Json chop() {
        if (world_.get(x_, y_) != 'T') {
            throw std::runtime_error("No tree at " + std::to_string(x_) + "," + std::to_string(y_));
        }
        wood_ += 1;
        return wsi::Json{{"wood", wood_}};
    }

 private:
    Forest& world_;
    std::string name_;
    int x_ = 0;
    int y_ = 0;
    int wood_ = 0;
};
```

`wsi::names(...)` names the arguments. Their JSON Schema comes from the C++ parameter types. A parameter of type `wsi::Json` accepts any JSON value, which is what an undeclared Python or Node argument does. A method that returns `void`, or JSON `null`, is reported as `{ "ok": true }`.

### Declaring arguments

`bind` takes the description the model sees. Pass `wsi::args(...)` when the schema should not be inferred, for example a string enum. A schema failure counts as a failed action and uses the one retry.

```cpp
bind(&Ferryman::cross, "cross",
     "Cross to the other bank.",
     wsi::args(wsi::enumeration("passenger", {"wolf", "goat", "cabbage", "none"})));
```

| C++ parameter | JSON Schema | Accepted values |
| --- | --- | --- |
| `int` and other integers | integer | integers. `true` and `false` are rejected |
| `float`, `double` | number | integers and floats |
| `std::string` | string | strings |
| `bool` | boolean | `true` and `false` |
| `std::vector<T>` | array | arrays, and each item when the item type is set |
| `wsi::Json` | unconstrained | any JSON value |
| `wsi::enumeration` | string enum | one of those values |
| `std::optional<T>` | same as `T`, not required | omitted, `null`, or a value of `T` |

Argument names must match the method parameters in order. A missing required argument fails before the method runs. Extra keys are ignored. `declare("fly")` records a name that must be bound before `start`; a missing method throws.

### Turns

`turn()` does not choose the action. It unblocks that session's `wait`. The platform reads `see()`, calls one action, and reports back.

```cpp
wsi::AbortSignal signal;
result = ada.turn(wsi::TurnOptions{.timeout_ms = 30000, .signal = &signal});
```

| Field | Meaning |
| --- | --- |
| `action` | Tool the model called |
| `args` | Arguments it passed |
| `result` | What your method returned, after a JSON round trip |
| `attempts` | `1`, or `2` when the first call failed and the retry succeeded |
| `usage` | `prompt_tokens` and `completion_tokens` for that turn |

The default timeout is 60 seconds. Pass `signal` to abort the wait. Call `signal.abort()` and `turn()` throws that reason.

`turn()` blocks. In a game loop, `request_turn` plays the turn without blocking and calls back once, with the result or the error `turn()` would have thrown. `handle.is_busy()` is true while a turn is being played.

```cpp
ada.request_turn([](const wsi::TurnOutcome& turn) {
    if (turn.ok()) std::cout << turn.result->action << "\n";
});
```

`handle.stop()` ends that session. `agents.close()`, also run by the destructor, stops every session on the server. The platform process keeps running.

`agents.interrupt()` closes the platform socket from any thread, for good. A `start()` that is waiting throws. A `turn()` that is waiting keeps waiting, and sessions stay until `close()`.

### Game thread

`see()` and the player's actions run on the SDK's threads. When they touch objects that belong to one thread, set `invoke_on` to queue them there. `request_turn` callbacks go the same way.

```cpp
wsi::AgentServer agents(wsi::AgentServerOptions{
    .invoke_on = [&](std::function<void()> task) { frame_tasks.push(std::move(task)); },
});
```

`StartOptions::invoke_on` does the same for one player, in place of the server's.

The thread that runs those tasks must not block on `turn()`, because the turn needs it to run `see()`. Use `request_turn` there. Any thread may call `stop()` and `close()`.

### Errors

| Error | When |
| --- | --- |
| `PlatformAuthError` | The platform rejected the key |
| `ProtocolVersionError` | This SDK and the platform disagree on the protocol |
| `TurnFailedError` | The action and the retry both failed. `error.attempts()` lists both calls |
| `TurnTimeoutError` | The platform did not finish within `timeout_ms` |
| `ConnectionLostError` | The SDK stopped trying to reconnect. Every session has ended |
| `SessionEndedError` | The platform ended the session. The turn in flight and every later `turn()` throw it. Start a new session to keep playing. A local `stop()` is not this error |

The SDK reconnects with backoff. A disconnected session can be resumed for 30 seconds. If the platform refuses that resume, or sends `session_stopped` while the session is still open, the turn in flight and every later `turn()` throw `SessionEndedError` and listeners receive `sessionEnded`. A refused resume ends that session only. The connection stays up and does not open another socket for it. After 8 failed attempts, or a login the platform refuses, the SDK stops trying and emits `connectionLost`.

### Several characters

One `AgentServer` hosts every character, and one platform key covers the whole game. Each `start()` is its own session and carries that character's `player_id`. The offline test platform does not require one.

```cpp
auto ada = agents.start(ada_villager, wsi::StartOptions{.name = "Ada", .goal = "Chop the tree", .player_id = ada_id});
auto bea = agents.start(bea_villager, wsi::StartOptions{.name = "Bea", .goal = "Carry wood home", .player_id = bea_id});

ada.turn();
bea.turn();
```

The game decides whose turn it is by calling `turn()` on that handle.

### Events

`agents.on` hears every session. `handle.on` hears one session. The returned `Subscription` unsubscribes when it is destroyed.

| `event.type` | Fields |
| --- | --- |
| `action` | `session_id`, `action`, `args` |
| `subgoal` | `session_id`, `action`, `args`, and `error` when the call was rejected. `args` includes `id` when the platform assigned or received one |
| `retry` | `session_id`, `action`, `args`, `error` |
| `turnFailed` | `session_id`, `error`, and `action` / `args` when the retry was a real tool |
| `memory` | `session_id`, `about`, `note`. The platform sends this when platform memory is on. An error on the wire is ignored |
| `relationship` | `session_id`, `about`, `affinity`, `label`, `change`, `because`. An error on the wire is ignored |
| `sessionEnded` | `session_id` and `error`, the raw platform text. Empty when the platform sent none |
| `disconnected` | none. No `session_id` |
| `reconnected` | none. No `session_id` |
| `connectionLost` | `error`. No `session_id`. The SDK stopped trying to reconnect, and every session has ended |

`disconnected`, `reconnected`, and `connectionLost` are connection events. They are delivered to `agents.on` only.

### Action history

Every `start()` records that character's calls in one SQLite file, `.wsi/agent-memory.sqlite` in the process's current directory. The directory is created on the first `start()`. Deleting it is safe. The next start creates it again.

The next `see()` view includes `done`, oldest first, with the last 50 calls for that session:

```json
{
  "x": 1,
  "y": 0,
  "done": [
    { "action": "move", "args": { "dx": 1, "dy": 0 }, "ok": true }
  ]
}
```

A refused call is `{ "ok": false, "error": "..." }`. A new `start()` has an empty `done` list. Past 50 calls, older ones become a single summary at the front of `done`: a count for each action, and the last error when one of them failed. Stopping the session deletes its rows. Two characters on one server share the file and see only their own rows. The name on each row is the `name` passed to `start()`, or the player type name.

```cpp
wsi::AgentServer agents(wsi::AgentServerOptions{.memory_path = "saves/agents.sqlite"});
```

`AgentServerOptions{.memory = false}` turns the local file off. The view then has no `done` field.

`StartOptions{.memory = true}` is a different switch. It asks the platform to keep this character's memory and relationships, including across sessions. The local `done` list is left out of the view even when the file is on. `handle.observe(text, about)` records an event without a turn. It does nothing unless the session was started with platform memory, and it does nothing against the offline loop. `handle.relationships()` returns how the character feels about each person, keyed by lower-case name. `session_started` fills that map, and a `relationship` event updates one entry. The last copy remains after the platform ends the session.

### Goal and instructions

`goal` is added to the model prompt for that character. `instructions` on `start()` is appended to the default prompt. `instructions` on `AgentServer` replaces the default prompt for every character on that server. `own_instructions = true` sends only the `instructions` passed to that `start()`. The default prompt and the server prompt are left out.

`max_actions` is how many game actions one turn may play: 1, 2, 3, or 4. Leave it unset and the platform plays one. Any other value throws before the socket opens. When the platform sends `steps`, `TurnResult::steps` lists each game action. A subgoal call is not a step. When `steps` is absent, the field is empty.

`subgoals = false` tells the platform to drop `add_subgoal`, `update_subgoal`, and `complete_subgoal`. The platform owns those tools. The SDK only forwards the flag on the live `start_session` and emits a `subgoal` event when the platform reports one. The offline loop follows the same flag with its own board. `handle.subgoals()` returns the active ones, each with `id`, `objective`, and `progress`.

### World

`World` builds a living world on top of the agent player, so a game does not write a view or actions per character. The game provides places, things with activities, and a `wsi::Body` per character with `position`, `move_to`, `stop` and `say`. `World` gives each character its actions (`say`, `go_to`, `approach`, `use`, `join`, `follow`, `invite`, `give`, `emote`, `idle`), carries speech between characters and players, and decides when a character needs a turn. Who each character is comes from its story in the web app.

```cpp
#include "wsi/world.hpp"

wsi::AgentServer agents;
wsi::World world(agents, {.name = "Sandy Shores", .about = "A small beach town."});
world.add_place("cafe", {60, 0}, "Mia's cafe");
world.add_thing("espresso_machine", {
    .position = {64, -4},
    .activities = {{"make_coffee", {.description = "Make a coffee", .seconds = 6, .gives = "coffee"}}},
    .place = "cafe",
});
world.add_character({.id = mia_character_id, .name = "Mia", .body = mia_body, .home = "cafe"});
world.add_person("Alex", [&] { return alex.position(); });
auto listening = world.on([](const wsi::WorldEvent& event) { show(event); });
world.start();
world.say("Alex", "Hi Mia!");

while (running) {
    world.update();
    draw();
}
```

Call `world.update()` every frame, and use `World` only from that thread. Bodies, callbacks and events run inside `update()`, so they may touch game objects. It needs no `invoke_on`. `add_character` waits for the platform, so call it while loading. Nothing else blocks. The `AgentServer` must outlive the world.

`move_to` receives a callback. Call it with `true` on arrival, or `false` when the walk was interrupted, from any thread.

An activity with `shared = true` can be done by several people at once. Tell the world what a player is doing, and a character doing the same activity is told they are doing it together:

```cpp
world.start_person_activity("Alex", "boombox", "dance");
world.stop_person_activity("Alex");
```

`CharacterOptions::actions` adds actions only your game has.

A failed turn is tried again after `retry_seconds`, then more slowly. A character whose session ended gets a new one before its next turn, and a `restarted` event is emitted. When the connection is lost for good, `World` stops giving turns.

No character takes a turn while no player is in the world, unless you set `pause_when_empty = false`. `pause()` also closes every character's session, and `resume()` opens new ones.

### Testing without a platform

`wsi::testing::create_test_platform` runs the same wait, act, and retry loop in memory. The script is the list of tool calls, in order. No key and no socket. Every session on that server consumes the script from one shared queue.

```cpp
#include "wsi/testing.hpp"

wsi::AgentServer agents(wsi::AgentServerOptions{
    .inline_platform = wsi::testing::create_test_platform({
        wsi::testing::call("move", wsi::Json{{"dx", 1}, {"dy", 0}}),
        wsi::testing::call("chop"),
    }),
});
```

When the script runs out, the stand-in model calls `wait`, which is not an action, so the turn fails. `create_test_platform_decisions` takes one list of calls per model decision, so a list with several game actions plays them in one turn, up to `max_actions`. The subgoal tools work in a script too, and are not a move. Pass a `wsi::testing::Model` to choose actions in code.

### Where each piece runs

| | Game process | Platform |
| --- | --- | --- |
| World and player methods | yes | |
| Tools (`see`, actions, `wait`) | yes | calls them |
| Whose turn it is | `turn()` | |
| Which action to take | | the model |
| Model API key | | yes |

### Logging

Pass a `Logger` to print SDK warnings. Leave the functions empty and nothing is written.

```cpp
wsi::Logger logger;
logger.warn = [](const std::string& message) { std::cerr << message << "\n"; };
wsi::AgentServer agents(wsi::AgentServerOptions{.logger = logger});
```

### Protocol

`wsi/protocol.hpp` exports the wire constants and `kProtocolVersion`. The Node SDK's copy is `src/protocol.ts`. The Python SDK's copy is `whitesands.agent_player.protocol`. The C# SDK's copy is `WhiteSands.AgentPlayer.Protocol`. A change to the wire format has to land in every place. Game code uses `AgentServer` and does not include the protocol header.

Messages on the socket use the same camelCase fields as the other SDKs (`sessionId`, `promptTokens`, `inputSchema`). The C++ API uses snake_case (`session_id`, `prompt_tokens`).

### Differences from the other SDKs

- Actions are registered with `bind`, because C++ cannot list a class's methods at run time.
- `World` runs from `world.update()`, because there is no event loop to run on.
- There is no Windows build. The WebSocket client uses POSIX sockets.

## This repository

| Path | Role |
| --- | --- |
| `include/wsi` | Public headers |
| `src` | The SDK |
| `examples/forest.cpp` | Two villagers, bound methods |
| `examples/courier.cpp` | An integer argument and a goal |
| `examples/ferry.cpp` | One passenger chosen each turn |
| `tests` | The same cases as the other SDKs. `world-fixture.json` is the same file in each |

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
./build/wsi_forest
./build/wsi_courier
./build/wsi_ferry
```

Forest, courier, and ferry replay a script. Add `--remote` to forest or ferry to connect to `wss://api.whitesandsint.com`:

```sh
PLATFORM_KEY=pk_... ./build/wsi_forest --remote
PLATFORM_KEY=pk_... ./build/wsi_ferry --remote
```

Releases are recorded in [CHANGELOG.md](CHANGELOG.md).
