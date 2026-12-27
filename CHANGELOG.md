# Changelog

## Unreleased

- `World` (`wsi/world.hpp`): describe places, things and characters once. It builds each character's view and actions, carries speech, runs shared activities with players, and decides when a character gets a turn. The game calls `update()` every frame. It behaves like `World` in the other SDKs.
- `StartOptions::invoke_on` sets the executor for one player. `wsi::described` adds a sentence about an argument for the model. `start()` may be called from several threads at once.
- `handle.subgoals()` returns the subgoals the model is working on, and `handle.is_busy()` tells whether a turn is being played.
- `handle.request_turn(callback)` plays a turn without blocking, for a game loop. `AgentServerOptions::invoke_on` runs `see()`, the player's actions, and that callback on a thread the game chooses.
- A `connectionLost` event is emitted when the SDK stops trying to reconnect. Every session has then ended, and `turn()` throws `ConnectionLostError` at once. A login the platform refuses during a reconnect used to leave turns waiting out their timeout.
- A start the platform refuses throws the platform's reason at once. It used to wait 15 seconds and report a timeout.
- `player_id` is checked before connecting, like `max_actions`.
- A socket whose resume failed, or was not answered in 15 seconds, is closed before the next attempt. Starting and stopping no longer miss an answer that arrives early.
- `platform_url` is a normal option for connecting to another platform. Without it the SDK uses `wss://api.whitesandsint.com`, as before.
- `create_test_platform_decisions` plays several actions in one turn, and the offline loop follows `max_actions` and `subgoals`. A model that throws fails that turn, not the session.
- The SDK and its CMake project report the real version. 1.2.0 reported 1.1.0 to the platform, and 1.0.0 to CMake.

## 1.2.0

- `start()` takes `memory`, `max_actions`, `subgoals`, and `own_instructions`. `memory` asks the platform to keep memory and relationships and leaves the local `done` list out of the view. `observe()` records an event without a turn. `relationships()` reads how the character feels. `memory` and `relationship` events are not a failed turn.
- `max_actions` is 1 to 4 game actions on one turn. `TurnResult::steps` lists them when the platform sends the list. Subgoal calls are not steps.
- `subgoals = false` tells the platform to drop its subgoal tools. The platform owns those tools. The offline loop still runs its own board for tests.
- `own_instructions` sends only the instructions passed to `start()`, without the default prompt.
- `session_stopped`, or a resume the platform refuses, rejects the turn in flight and every later `turn()` with `SessionEndedError` and emits `sessionEnded`. A refused resume does not open another socket.

## 1.1.0

- A platform session requires `player_id`, the character UUID from the web app. One platform key covers every character in the game. `start_session` sends that id as `playerId`.
- `subgoal` is its own listener event. `add_subgoal`, `update_subgoal`, and `complete_subgoal` are no longer reported as a failed turn. `turn()` still returns the game action.
- The offline test loop accepts those three tools, up to four calls in a turn, and keeps the list only for that session.
- Action history past the latest 50 calls for a session is folded into one summary. Stopping the session deletes its rows.

## 1.0.0

First release of the C++ agent player SDK. It speaks the same protocol as `@whitesands/agent-player`, `whitesands.agent_player`, and `WhiteSands.AgentPlayer`.

- `AgentServer` reads `WSI_PLATFORM_KEY` and connects to `wss://api.whitesandsint.com`. The address is not configurable.
- Players become tools through `bind` and `bind_see`. Argument schemas come from the method signature. `wsi::Json` parameters stay unconstrained.
- `turn()` blocks until the platform reports the action, arguments, result, attempt count, and token usage.
- Typed errors, event listeners, turn timeouts, and abort signals.
- Reconnect with session resume, heartbeat, and a protocol version handshake.
- `create_test_platform` runs the production loop offline.
- Action history is written to `.wsi/agent-memory.sqlite`. Pass `memory = false` to turn it off.
