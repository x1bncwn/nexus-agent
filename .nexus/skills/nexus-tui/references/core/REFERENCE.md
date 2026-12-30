# nexus-tui Core

The `nexustui` single-header library: widget tree + `App` event loop.

## The update model (law)

- `App::post(callback)` — thread-safe; queues the callback onto the loop
  thread AND triggers a redraw after the queue drains. This is how ALL
  worker→UI communication flows.
- `App::update()` — wake + redraw, but `App::run` already sets
  `needs_render = true` after every registered-key dispatch, every posted
  callback, and every timer callback. So explicit `app.update()` calls are
  redundant.
- Timers (`app.add_timer(ms, cb)`): the ONLY legitimate use is animation
  cadence (a spinner's tick). Content must never wait on a timer.

## Key dispatch order

Registered keys fire FIRST, then the focused widget, then dialogs, then
root/spatial. Consequences:

- New bindings must bail out when a dialog is open
  (`for (auto &d : app.dialog_stack) if (d->is_open) return;`).
- The Input swallows every key while focused; scroll keys etc. must be
  `register_key` bindings with `consume=false` where dialogs must see them.
- A Ctrl+letter key decodes as key=<letter> + ctrl — register with
  `/*ctrl=*/true`.

## Threading

Two threads touch the UI: the loop thread (everything) and background
workers (only `App::post`). Shared buffers are mutex-guarded; workers
append, posted paints read.
