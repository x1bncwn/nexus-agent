# deepseek-recipe — reference notes (surveyed 2026-10-24)

Rust workspace (plus Python bindings) converting API requests in multiple
wire dialects (Messages, Chat Completions, Responses) into one canonical
Conversation format, rendering conversations into DeepSeek V4/V4.1 prompts,
encoding to token IDs with an attached tokenizer, and parsing model output
back into protocol responses. The caller provides inference, tool
execution, and HTTP transport — the library owns format translation only.

## Layout

- deepseek-recipe — protocol conversion + model-output parsing
  (src/protocol, src/request, response.rs, stream, error_response.rs)
- deepseek-recipe-core — shared types: conversation.rs, messages.rs,
  tools.rs, prompt.rs, special_tokens.rs, json.rs, multimodal/
- deepseek-recipe-encoding — V4/V4.1 prompt rendering + tokenizer bridge
  (src/v4, src/tokenizer.rs); the `prompt!` macro lives in -macros
- deepseek-recipe-image — image fetching + preprocessing; OpenCV for V4.1;
  `ReqwestImageFetcher` connects anywhere by default → install a
  `DestinationFilter` when URLs come from untrusted requests
- deepseek-recipe-python — PyO3 bindings; encoding-decoding-demo (web UI
  that renders prompts, highlights special tokens, parses output);
  server-rs / server-py — Axum/FastAPI mock-inference examples

## What nexus-agent already has (same discipline)

- Typed parse gate + tool-call/envelope headers (envelope_text.h,
  tool_call_parse.h) = the same "output parsing is a first-class layer"
  rule: reasoning content, tool calls, JSON object output, and stop
  sequences each get dedicated parse paths here.
- Web policy URL validation (web_policy.h DestinationFilter equivalent:
  public-IP gates, same-origin redirects) = the image crate's untrusted-
  URL posture.
- Provider-compat knobs as config data = the spirit of
  `OutputConstraint`/`ConversionOptions`: format policy travels as data,
  not code branches.

## Portable — unported

- **Canonical Conversation intermediate format** (core/conversation.rs):
  every wire dialect converts into ONE internal shape before rendering,
  and output parses back through it. nexus-agent converts OpenAI shapes
  directly; a canonical intermediate is the structural path to multi-
  dialect support without per-dialect engine forks.
- **Mode-aware max_tokens resolution** (`ConversationRequest::
  resolve_max_tokens`): prompt+max_tokens checked against the context
  limit; defaults 8192 non-thinking / 65536 thinking / 131072 thinking
  at `max` effort. We surface the honest length-cut Info row (A.3) but
  have no mode-aware defaults — this is the concrete shape of handoff
  queue item 5 (deepseek compressed-KV/max_tokens research).
- **Reasoning-token accounting via attached tokenizer** (stream +
  -encoding/tokenizer.rs): usage reports `reasoning_tokens` by encoding
  the reasoning content when a tokenizer is attached. Our token
  accounting is chars/4 estimates; an attachable tokenizer seam would
  give true reasoning vs completion splits.
- **Special-token vocabulary as a module** (core/special_tokens.rs):
  the prompt grammar (V4 vs V4.1 differ) is data in one place. Our
  prompts are whole files; a special-token/rendering seam would let
  model-family prompt dialects ship as data.
- **Chat Completions `prefix` continuation** (request conversion):
  seeded continuation of a partial assistant turn — relevant to our
  length-continue path (the joined partial could re-request with the
  prefix instead of a nudge).
- **Deferred tool loading** (V4.1): tool search executed client-side in
  Responses, deferred definitions in Messages — a heavier-weight cousin
  of our two-phase skill catalog; useful if the tools array ever
  outgrows the context budget.
- **encoding-decoding-demo pattern**: a local web UI that renders the
  exact prompt a request produces and highlights special tokens. A
  nexus-agent equivalent (dump prompt per request, render with token
  boundaries) would make prompt-dialect debugging visual. We already
  have LLAMA_DUMP_REQUEST_DIR; the missing half is the viewer.

## Design rules worth copying

1. **Library owns translation; caller owns transport/inference.** Clean
   seam — everything swappable, nothing ambient.
2. **One canonical format inside; adapters at the edges.** Dialects
   never fork the core engine.
3. **Schema validation at conversion time, enforcement optional at the
   backend** (`OutputConstraint` in InferenceOptions) — validate early,
   enforce where it's cheap; never assume.
4. **Untrusted URLs get a destination filter by default posture**, not
   by afterthought.
5. **Tokenizer is an attachment, not a dependency** — encoding,
   counting, and prompt rendering degrade gracefully without it.
