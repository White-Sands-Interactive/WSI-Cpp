# Changelog

## Unreleased

- A platform session requires `player_id`, the character UUID from the web app. One platform key covers every character in the game. `start_session` sends that id as `playerId`.
- `subgoal` is its own listener event. `add_subgoal`, `update_subgoal`, and `complete_subgoal` are no longer reported as a failed turn. `turn()` still returns the game action.
- The offline test loop accepts those three tools, up to four calls in a turn, and keeps the list only for that session.
- Action history past the latest 50 calls for a session is folded into one summary. Stopping the session deletes its rows.
- `start()` takes `memory`, `max_actions`, `subgoals`, and `own_instructions`. `memory` asks the platform to keep memory and relationships and leaves the local `done` list out of the view. `observe()` records an event without a turn. `relationships()` reads how the character feels. `memory` and `relationship` events are not a failed turn.
- `max_actions` is 1 to 4 game actions on one turn. `TurnResult::steps` lists them when the platform sends the list. Subgoal calls are not steps.
- `subgoals = false` tells the platform to drop its subgoal tools. The platform owns those tools. The offline loop still runs its own board for tests.
- `own_instructions` sends only the instructions passed to `start()`, without the default prompt.
- `session_stopped`, or a resume the platform refuses, rejects the turn in flight and every later `turn()` with `SessionEndedError` and emits `sessionEnded`. A refused resume does not open another socket.

## 1.0.0

First release of the C++ agent player SDK. It speaks the same protocol as `@whitesands/agent-player`, `whitesands.agent_player`, and `WhiteSands.AgentPlayer`.

- `AgentServer` reads `WSI_PLATFORM_KEY` and connects to `wss://api.whitesandsint.com`. The address is not configurable.
- Players become tools through `bind` and `bind_see`. Argument schemas come from the method signature. `wsi::Json` parameters stay unconstrained.
- `turn()` blocks until the platform reports the action, arguments, result, attempt count, and token usage.
- Typed errors, event listeners, turn timeouts, and abort signals.
- Reconnect with session resume, heartbeat, and a protocol version handshake.
- `create_test_platform` runs the production loop offline.
- Action history is written to `.wsi/agent-memory.sqlite`. Pass `memory = false` to turn it off.
