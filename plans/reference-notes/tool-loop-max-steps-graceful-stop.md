# The tool-loop cap that ends gracefully (the opencode max-steps port)

**Status:** implemented 2026-12-12. `inference.max_tool_iterations` (default
**128**, `0` = unbounded) caps the tool ROUNDS one turn may run; at the cap
the turn takes one final, tool-free step and the model answers with a
text-only summary. The old hard error (`tool-call loop exhausted maximum
iterations (64)`) is gone. Pin: `tests/test_tool_loop_cap.cpp`. A same-day
review added three things this note records: the compaction gate on the
final-step re-arm, the trip-wire round's prose (live + durable), and the
non-default knob's INFO log.

## The symptom

A live turn died with:

```
Error: tool-call loop exhausted maximum iterations (64)
```

The turn was LEGITIMATE: it ran 64 tool rounds (one `shell` call took 270 s),
the durable work was all there — but the engine replaced the model's reply
with an error row and the operator lost the handoff ("what was done, what
remains"). The cap was a hard bail, not a budget.

## The reference contract (opencode, `~/claude/opencode`)

`packages/core/src/session/runner/max-steps.ts` defines `MAX_STEPS_PROMPT`:
"CRITICAL - MAXIMUM STEPS REACHED … Tools are disabled until next user input.
Respond with text only", with an explicit required shape — state that the
limit was reached, summarize what was accomplished, list what remains,
recommend what to do next, and "Any attempt to use tools is a critical
violation."

`packages/core/src/session/runner/llm.ts` (the `stepLimitReached` branch)
delivers it two ways:

- the prompt is appended to the FINAL request's transcript as an assistant
  message;
- `toolChoice: "none"` disables the calls;
- **the tools definitions stay on the wire** — the comment says why: "Keep
  tool definitions on the final Step to preserve the provider's cached
  prefix." Dropping the catalog would change the cached prefix and pay a
  cache miss for one request.

The final step is a normal step: its text is the turn's answer.

## Our implementation (deliberate deviations marked)

`src/core/llama_client.h`: `LlamaConfig::maxToolIterations` (int, default
128, `0` = unbounded), parsed from `inference.max_tool_iterations`
(`src/config.cpp`), schema + example updated.

`src/core/llama_client.cpp`:

- `stepToolCallPending` increments the per-turn counter. Past the cap it sets
  `req.finalStepNoTools`, appends `kMaxStepsPrompt` as an assistant message
  (the port of `MAX_STEPS_PROMPT`, adapted to our tool vocabulary) and
  re-arms the request.
- **The compaction gate runs FIRST** (the 2026-12-12 review): every
  prompt-shipping request is gated, and this branch bypasses BuildingBody's
  gate. The call must precede the transient instruction — the gate rebuilds
  `req.messages` from the log's projection, so an un-logged message appended
  first would be silently dropped.
- **The trip-wire round's prose is emitted AND persisted** (the review): the
  request that DETECTS the cap is a normal reply carrying commentary. The
  branch used to return early, so the prose was neither painted live nor in
  the log — a resumed session (the replay) showed a transcript the live
  session never did. Now it rides the reply sink (live) and a text-only
  `assistant/message` surface event (durable), and the final request carries
  it as the SAME plain `{role, content}` message the projection emits — never
  an empty `tool_calls` array.
- **Deviation 1: the catalog is DROPPED, not `tool_choice:"none"`.** The
  final request ships no `tools` and no `tool_choice`
  (`buildRequestBody(..., suppressTools=true)`). Why: `tool_choice` support
  varies across our providers (the provider-compat data has no universal
  guarantee), and dropping the catalog removes the tool CONTRACT from the
  request — the model is never offered a tool in the final step. (It does not
  remove the capability on the schema carrier: that carrier writes the call
  as text and can still emit one — Deviation 2.) The cost is one cache-miss
  request; the guarantee is strictly stronger. (opencode's reason to keep the
  definitions does not apply: our request builder makes no prefix-cache
  promise.)
- **Deviation 2: the schema carrier's leftover call is dropped.** In schema
  mode the model writes the native assistant message as TEXT — it can still
  emit a tool call in the final step even with no catalog. `finalStepNoTools`
  clears `reply.toolCalls` and takes the prose as the answer.
- A blank prose (the model wrote ONLY a tool call) closes with an honest
  note — never with silence.
- The final step's prose becomes `finalReply` with `finalOk=true`: the turn
  ends like any other, the reply row paints, the transcript is complete.
- **The steer drain** (the sibling close sites): a Ctrl+S that arrived while
  the final step was in flight is echoed + drained + re-armed — it never
  strands until the next turn.

## The arithmetic (the pin asserts it)

`cap` tool rounds EXECUTE, the next tool call (request `cap+1`) is refused —
it is the trip wire that only *detects* the cap, its catalog still ships —
and then ONE tool-free final step (request `cap+2`) produces the summary. So
a capped turn is `cap + 2` requests; with cap 3 the test sees 5, with cap 2
it sees 4. `0` = unbounded (no trip wire, no final step).

## What the pin covers (`tests/test_tool_loop_cap.cpp`)

- the cap fires at the configured count (not one early or late);
- the final request carries no `tools` member and no `tool_choice` member
  (parsed JSON, structural checks — never a text search);
- the model's final prose is the turn's reply (`finalOk`, non-empty);
- a tool call emitted in the final step is dropped and the prose survives;
- the trip-wire round's prose reaches the live sink, the durable log, and the
  final request's messages (the plain `{role,content}` shape);
- a steer during the final step drains and re-arms (no strand);
- `inference.max_tool_iterations` parses into `LlamaConfig`
  (`tests/test_provider_knobs.cpp`). **`0` is PARSE-pinned, not
  behaviorally**: the runtime branch is `cap > 0`, trivial by inspection;
  no test drives an unbounded turn (a behavioral pin is deferred, and this
  note does not claim one).

`tests/test_subagent.cpp`'s old cap pin (`ok == false` + the error string)
was replaced: the contract it pinned is gone by decision; the new pin asserts
the turn TERMINATES, `ok == true`, the turn is closed, the reply non-empty.

## The lesson (portable)

An iteration cap is a BUDGET, not an error: at the limit, spend one more
request telling the model "tools are off — summarize" and let its text close
the turn. The operator keeps the handoff, the transcript stays honest, and
the durable work is never orphaned behind an error row. Any engine that
counts tool rounds needs this final step — and a trip-wire request that only
DETECTS the cap, distinct from the final step that ANSWERS it.
