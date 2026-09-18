# nexus-tui Core

The `nexustui` single-header library: widget tree + `App` event loop.

## The update model (law)

- `App::post(callback)` — thread-safe; queues the callback onto the loop
  thread AND triggers a redraw after the queue drains. This is how ALL
  worker→UI communication flows (src/main.cpp's agent event sink).
- `App::update()` — wake + redraw, but `App::run` already sets
  `needs_render = true` after every registered-key dispatch, every posted
  callback, and every timer callback. So explicit `app.update()` calls are
  redundant — this repo has none.
- Timers (`app.add_timer(ms, cb)`): the ONLY legitimate use is animation
  cadence (the 250ms busy-tick that spins the spinner and ticks the
  thinking-header seconds). Content must never wait on a timer.

## Key dispatch order

Registered keys fire FIRST, then the focused widget, then dialogs, then
root/spatial. Consequences:

- New bindings must bail out when a dialog is open
  (`for (auto &d : app.dialog_stack) if (d->is_open) return;`).
- The Input swallows every key while focused; scroll keys etc. must be
  `register_key` bindings with `consume=false` where dialogs must see them.
- Ctrl+T decodes as key='t' + ctrl — register with `/*ctrl=*/true`.

## Threading

Two threads touch the UI: the loop thread (everything) and the agent
worker (only `App::post` + the feed mutex). The delta buffers
(`TurnFeed`) are mutex-guarded; workers append, posted paints read.
