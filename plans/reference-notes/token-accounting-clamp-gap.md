# The clamp that counted the wrong prompt (the output-budget gap)

**Status:** CONFIRMED by measurement + fixed (2026-12-11). The clamp now
estimates from the exact wire body.

## The symptom

The clamp shrank `max_tokens` using a prompt estimate that was **too small**,
so the reply was clipped and the turn continued (`length-cut`) more often than
it should have. The live measurements:

| session | old estimate | the wire's real occupancy |
| --- | --- | --- |
| `s-20261211-101230` | 113,105 | 127,756 (`prompt_tokens`, body_len 507,749) |
| the later session | 146,680 | 217,789 (body_len 871,156 / 4) |

The gap was ~13% and ~49% — and it grew with the transcript.

## The root cause

The old estimate summed the `content` strings of the projected messages. But
the wire body carries more than the content:

- every **assistant turn with tool calls** also carries its `tool_calls`
  array — the function name, the description and the **arguments** (the
  arguments alone are kilobytes per call);
- the system prompt, the tools catalog and the response schema are in the
  body but not in the projection's content sum.

So the estimate was structurally blind to the part of the payload that grows
fastest.

## The fix

`estimateWirePromptTokens` (`src/core/build_request_body.h`) estimates from
the **serialized body** — the exact bytes that go on the wire — at the
repo's `chars/4` rate. The clamp now runs AFTER the body is serialized (and
re-serializes only when it actually clamps), so the number it reasons about
IS the number the provider receives.

The live rig (`/tmp/opencode/perf/clamp_rig.sh`) pins it:

```
[request-build] clamped max_tokens ... prompt ~17664 tokens
[generate] ... body_len=70657          (70657 / 4 = 17664 exactly)
```

The old content-only estimate said 17473 for the same request — a 765-byte
gap that grows with every tool call in the transcript.

## Why the wire body and not a smarter content sum

A smarter content sum would still be an estimate of an estimate: it would
have to re-derive the serialization (the escaping, the schema, the catalog)
to stay in sync with it. The body is already built — measuring it is exact by
construction, costs one `strlen` over a buffer the process already has, and
cannot drift from what is sent.

## The lesson (portable)

Any budget that guards an HTTP request must be computed from **what the
request is**, not from a proxy for it. The proxy (the message contents) is
missing exactly the parts that grow — the tool-call arguments — so the guard
binds late and in the wrong direction. Serialize first, measure the bytes,
then decide.
