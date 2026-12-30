# The distiller's schema-gate correction retry — 2026-12-30

## The report (operator, live)

"memory: the distiller's output failed the schema gate — the span is dropped,
third we've seen." — recurring; each occurrence permanently loses the span's
facts.

## The evidence (nexus-agent-1798610560.log)

```
01:12:43 [llama_client] [raw-call] role=distill providers=1 first=nim-distill
         model=nvidia/nemotron-3.5-lightning-30b-a3b thinking=off
01:12:43 [llama_client] [generate] endpoint=...integrate.api.nvidia.com...
         response_format=MISSING
01:12:52 [llama_client] generateRaw: ok, content=[{"fact": "REA executable
         recovery is fully implemented: src/core/tool_output.h contains
         deliveryNextForSpill (delivery.next = {"tool": "read_file", "args":
         {...}}), and it is wired into shell, job_ou...
01:12:52 [memory-capture] the distiller's output failed the schema gate
         (the span is dropped)
```

## The root cause

The distill model quoted a JSON shape INSIDE a fact string and left the inner
quotes UNESCAPED — invalid JSON at the string boundary (`delivery.next = {`
then a bare `tool` token). `parseDistillRecords` is all-or-nothing (correctly)
so the whole body is rejected, and the failure path advances the watermark —
the span's facts are lost permanently (the qt-irc-test rogue-endpoint rule:
a junk-answering endpoint must not re-distill the same span forever).

The trigger class: spans whose work log contains code/JSON-heavy content
(the fact worth keeping QUOTES the shape). The contract
(`captureContract`/`distillSystemPrompt`) teaches the array shape but says
nothing about escaping quotes inside fact strings or about quoting code at
all. The small fast distill model (30B-A3B lightning) mangles the escaping.

## The fix (two layers, both small)

1. **Contract reinforcement (prevention)** — `captureContract` gains the
   escaping rule: a double-quote inside a fact string must be escaped, or
   (preferred) code/config/JSON content is described in prose, never quoted
   verbatim. This removes the trigger class itself.

2. **One correction retry (safety net)** — the compaction summarizer's
   two-attempt precedent (llama_client.cpp:1418, the 2026-12-27 echo fix):
   the FIRST gate failure earns ONE re-issue carrying
   `distillCorrectionAddendum(raw)` — the re-issue instruction + a bounded
   (2000-char) echo of the unparseable response, so the model sees its own
   escaping mistake. The second failure takes the existing drop path
   (watermark advances — the bounded/rogue-endpoint contract is preserved).
   A transport failure (Error:/empty) on the retry does NOT consume the span:
   it reports + returns false (the span stays for the next pass — the same
   contract as the first attempt's refusal/empty paths).

The retry rides the SAME call spec (system prompt + distill role). No config
knob (the compaction precedent hardcodes its one retry; a knob can come if
the operator wants one).

## Sites

- `src/core/memory_capture.h` — `kDistillEchoCap`,
  `distillCorrectionAddendum()`, the contract sentence.
- `src/core/memory_capture.cpp` — the retry block in `pass()` (between the
  gate and the write loop).

## The pins

Pure (`tests/test_memory_capture.cpp`):
- the live corruption class: a fact quoting a JSON shape with UNESCAPED
  quotes fails the gate; the escaped form of the same content passes.
- the addendum's echo bound (arithmetic: bounded size for an oversized raw).

Loop (`tests/test_memory_distill_retry.cpp` — new, sequenced fake endpoint:
one body file per request + a hit-counter file; the typed oracle is the
call count + the store state + the watermark):
- (a) recovery: bad first + good second → the record lands, hits == 2,
  watermark == the span's last seq.
- (b) bounded: bad twice → no records, watermark advances, hits == 2 (a
  third well-formed body is NEVER served — the marker fact is absent).
- (c) no waste: good first → hits == 1, the record lands.
- (d) refusal: no distill provider → the call is refused, NO correction
  retry fires (hits == 0), the watermark holds, pass() == false.

## The mining context (the parallel thread)

This defect interrupted the reference-notes mining (the candidate list lives
in plans/2026-12-30-reference-notes-mining.md). The next port candidate after
this fix: the REPEAT TOOL GUARD (dsh packages/guard/repeat-tool-reminder +
kimi toolDedupe converge on it; design studied — advisory chains keyed by
(name, canonical args), thresholds 3/5/8, transparent excludes, restart-set
for waiting tools, per-turn state).