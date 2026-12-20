# NVIDIA NIM — provider-compat facts (verified live 2026-10-30)

Durable notes from diagnosing a live HTTP 400 on `minimaxai/minimax-m3.1-flash`
through `https://integrate.api.nvidia.com/v1/chat/completions`.

## max_tokens is the OUTPUT budget, not the context window

The prompt tokens ride ON TOP of `max_tokens`. A config that sets
`inference.max_tokens` equal to the model's CONTEXT window (262144 for
minimax-m3.1-flash per models.dev) makes EVERY request exceed the window,
even a two-word prompt:

```
HTTP 400 {"message":"Invalid request","type":"Bad Request","code":400,
          "details":{"type":"context_length","limit":262144,"actual":262324}}
```

`actual` = prompt + max_tokens. Bisected live: `max_tokens` 16384 / 65536 /
131072 all return 200; 262144 returns 400 with the error above. The rule:
`max_tokens <= context_window - prompt_tokens` (keep a margin — the token
estimate is chars/4 and under-counts dense text).

nexus-agent now CLAMPS the budget at request-build time
(`nexus::clampOutputBudget`, src/core/build_request_body.h): the runtime
window (from the models.dev catalog) minus the estimated prompt minus a
2048-token margin. A loud `[request-build] clamped max_tokens …` warning
fires when it bites. The operator's own fix stays in the config
(`max_tokens: 65536`).

## clear_thinking is GLM-specific — opt in per provider

`chat_template_kwargs.clear_thinking` is a GLM-5.x chat-template flag. NIM
passes `chat_template_kwargs` through to the template, so an unknown kwarg
is not rejected at the HTTP layer (verified: 200 with the kwarg present) —
but it is still a foreign flag on every other model. Operator ruling
2026-10-30: the `send_clear_thinking` gate defaults to FALSE and is
opt-in per provider block; `clear_thinking` (the value flag) alone never
ships anything.

## The streaming path used to swallow the server's rejection reason

On a streaming attempt the SSE write callback owns the bytes, so the
per-request `responseBody` stayed EMPTY and the hard-bail diagnostic printed
`body[0..300]=(empty)` — the server's own explanation of the 400 was lost.
`SseState::rawHead` now keeps the first 4 KiB verbatim and the 4xx
diagnostic falls back to it. When a provider rejects a request, the log now
carries the provider's JSON error object.

## Verified request shapes (all 200 unless noted)

`model`, `messages`, `max_tokens`, `stream`, `stream_options.include_usage`,
`temperature`, `top_p`, `seed`, `top_k`, `tools` + `tool_choice`,
`chat_template_kwargs.enable_thinking`, `chat_template_kwargs.clear_thinking`,
`reasoning_effort` — all accepted by NIM for minimax-m3.1-flash.

## Repro recipe (the app already dumps the exact body)

`LLAMA_DUMP_REQUEST_DIR=/tmp/dump ./nexus-agent` writes every outgoing
request body as `req-<reqId>-<seq>.json`; replay it verbatim:

```sh
curl -sS -X POST "$NVIDIA_URL" \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  --data @/tmp/dump/req-1-0.json
```

Then bisect by hand: remove one top-level field per request until the 400
disappears. Rotate keys between probes (NIM rate-limits per key: 429
`{"status":429,"title":"Too Many Requests"}`).

## Both tool-call carriers work on NIM (verified live 2026-12-06)

`minimaxai/minimax-m3.1-flash` through `integrate.api.nvidia.com` was the
live proving ground for the one-transport-shape unification:

* **native carrier** (no `response_format`): NIM structures the call —
  `delta.tool_calls` deltas carrying the NESTED entry
  (`{"id","type":"function","function":{"name","arguments"}}`, the
  `arguments` value a JSON-encoded string). The engine parses it into the
  typed reply (`[llm-branch] iter=0 mode=native outcome=toolCalls calls=2`).
* **schema carrier** (`response_format` = the native assistant-message
  schema): NIM returns 200 and the MODEL writes the same message as TEXT
  (`[llm-branch] iter=0 mode=schema outcome=toolCalls calls=2`). The
  entries it produced were the nested ones — the schema teaches the shape.
* The 19-tool catalog ships in BOTH carriers and NIM accepts it (200).

The practical consequence for a NIM-backed rotation: the carrier is a
per-provider knob, not a per-model fork. `tool_call_mode` picks who
WRITES the message; the history, the log and the UI are identical
afterwards.

## `function.arguments` must be a JSON OBJECT string — `""` is a 400 (verified live 2026-12-08)

NVIDIA's request validator rejects the WHOLE request when a tool call
ships `arguments: ""` (the empty string):

```
HTTP/1.1 400
{"message":"Invalid request","type":"Bad Request","code":400}
```

The OpenAI-native wire form requires `arguments` to be a JSON-encoded
OBJECT. A no-argument tool (e.g. `job_list`) must ship `"{}"` — the
empty string is not a JSON document and the gateway rejects the whole
conversation, not just the offending call.

The symptom is deceptive: the FIRST request of a session succeeds, then
EVERY subsequent request 400s, because the poisoned call is now part of
the replayed history. It also rotates across the provider pool (the
keys and models are innocent), and it survives a compaction.

Proven by bisection on the captured body (`LLAMA_DUMP_REQUEST_DIR`):

| body | result |
|---|---|
| `msgs[:39]` (ends before the call) | 200 |
| `msgs[:40]` (adds the call with `arguments: ""`) | **400** |
| `msgs[:41]` with `arguments: "{}"` | 200 |

The fix belongs in the ONE history writer (`src/core/history_message.h`):
an empty args object serializes to `"{}"`, never to `""`. The live round
and the replay projection share that writer, so one change covers both.

Things that were RULED OUT (all 200 with the same body): the User-Agent
(`curl/8.5.0`, `opencode/2.2.7/cli`, `nexus-agent/0.1 (+coding agent)`),
HTTP/2 vs HTTP/1.1 (libcurl defaults to h2 and NIM accepts it),
`max_tokens` (8k…262144), every request parameter individually and
combined, `role:"developer"`, and all four API keys. NIM is NOT
blocking the agent on any of those — the 400 is payload validation.

