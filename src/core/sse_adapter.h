#ifndef NEXUS_SSE_ADAPTER_H
#define NEXUS_SSE_ADAPTER_H

// Per-provider SSE parser layer. Ports the qt-irc-test design
// (docs/superpowers/specs/2026-07-22-llm-reasoning-vis-streaming-design.md §5e)
// into nexus: provider wire-shape drift is isolated in adapter
// implementations so the curl transport and `generate()` stay provider-
// agnostic.
//
// Live-verified facts (pkimi-cli `Chat.pmod`, NIM probes 2026-07-25):
//   - stream:true + response_format keeps the model schema-bound per-delta;
//     the accumulated deltas reassemble into the strict envelope.
//   - reasoning arrives as `choices[0].delta.reasoning_content` (DeepSeek)
//     or `choices[0].delta.reasoning` (some shims).
//   - Terminus is `data: [DONE]`; some servers just close.

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "core/json_util.h"

namespace nexus {

// One parsed SSE event. The transport folds these into the synthesized
// non-streaming-shaped chat-completion body.
struct SseEvent {
  enum class Kind {
    content_delta,    // choices[0].delta.content
    reasoning_delta,  // delta.reasoning_content (DeepSeek) / delta.reasoning
    tool_call_delta,  // native tool_calls[i] fragments (index/id/name/args)
    done,             // data: [DONE] (or provider-equivalent terminus)
    error             // hard error — caller triggers the fallback
  };
  Kind kind;
  std::string content;       // for content_delta / reasoning_delta / tool_call_delta
  std::string toolName;      // for tool_call_delta (may be empty mid-shard)
  std::string finishReason;  // for done: "stop" | "length" | ... ("" unknown)
  std::string toolId;        // for tool_call_delta (first fragment carries id)
  int toolIndex = 0;         // tool_calls[i]["index"] (0 when absent)
  // non-null when a chunk carries token accounting. A Document, not a bare
  // Value: it owns its allocator, so a moved SseEvent keeps it valid.
  rapidjson::Document usage;
  std::string errorMessage;  // for error
};

// Per-provider SSE parser. One instance per request attempt; not thread-safe,
// called only from that request's curl write callback.
class SseAdapter {
 public:
  virtual ~SseAdapter() = default;

  // Feed raw bytes off the wire. Buffers internally, splits on the frame
  // boundary this provider uses, JSON-parses each `data:` payload, and emits
  // zero or more events into `out`. Returns false on a hard parse failure
  // (caller may trigger the non-streaming fallback).
  virtual bool feed(const char* bytes, std::size_t n,
                    std::vector<SseEvent>& out) = 0;

  // Called when the response stream ends. Flush any partial frame left in
  // the internal buffer.
  virtual std::vector<SseEvent> finish() = 0;

  // HTTP status + Content-Type: the adapter says whether this response even
  // IS an SSE stream it can parse. False → caller falls back to
  // non-streaming for the attempt.
  virtual bool accepts(int httpStatus, const std::string& contentType) = 0;
};

// Factory. Unknown names fall back to the OpenAI-shape parser — server drift
// is more often OpenAI-compatible than not.
std::unique_ptr<SseAdapter> makeAdapter(const std::string& name);

}  // namespace nexus

#endif  // NEXUS_SSE_ADAPTER_H
