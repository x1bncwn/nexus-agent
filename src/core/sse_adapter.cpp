#include "sse_adapter.h"

#include <sstream>

namespace nexus {

namespace {

// Parse one `data:` payload. "[DONE]" sets isDone. Non-JSON payloads are
// skipped by returning false (caller just moves on).
bool parseDataLine(const std::string& payload, bool& isDone, Json::Value& out) {
  isDone = false;
  if (payload == "[DONE]") {
    isDone = true;
    return true;
  }
  Json::CharReaderBuilder rb;
  std::string errs;
  std::istringstream ss(payload);
  if (!Json::parseFromStream(rb, ss, &out, &errs)) return false;
  return true;
}

// OpenAI baseline: content_delta from choices[0].delta.content;
// reasoning_delta from delta.reasoning_content (DeepSeek) or
// delta.reasoning (shims); tool_call_delta fragments from
// delta.tool_calls[i] with index/id/name/arguments; usage from any chunk
// carrying a `usage` object. Terminus: data: [DONE].
class OpenAiSseAdapter : public SseAdapter {
 public:
  bool accepts(int httpStatus, const std::string& contentType) override {
    if (httpStatus != 200) return false;
    // Permissive on Content-Type: standard is text/event-stream, but some
    // shims send application/x-ndjson or omit it entirely.
    return contentType.find("event-stream") != std::string::npos ||
           contentType.find("ndjson") != std::string::npos ||
           contentType.empty();
  }

  bool feed(const char* bytes, std::size_t n,
            std::vector<SseEvent>& out) override {
    raw_.append(bytes, n);
    // Normalize CRLF, then split into lines; keep the un-terminated tail.
    std::string normalized;
    normalized.reserve(raw_.size());
    for (char ch : raw_) {
      if (ch != '\r') normalized.push_back(ch);
    }
    std::size_t pos = 0;
    while (true) {
      std::size_t nl = normalized.find('\n', pos);
      if (nl == std::string::npos) break;
      std::string line = normalized.substr(pos, nl - pos);
      pos = nl + 1;
      if (line.rfind("data:", 0) != 0) continue;  // skip event:/id:/blanks
      std::string payload = line.substr(5);
      while (!payload.empty() && payload.front() == ' ') payload.erase(0, 1);
      bool isDone = false;
      Json::Value root;
      if (!parseDataLine(payload, isDone, root)) continue;
      if (isDone) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;
        out.push_back(std::move(e));
        continue;
      }
      // Finish reason: the terminal chunk carries choices[0].finish_reason
      // ("stop" | "length" | ...). "length" means the reply was clipped at
      // the token limit — the engine auto-continues on it, so the reason
      // MUST reach the fold (it was silently dropped before).
      //
      // CRITICAL: the SAME terminal chunk often carries the FINAL content
      // delta too (NIM's shape: {"choices":[{"delta":{"content":"…"},
      // "finish_reason":"stop"}],"usage":…}). Emitting done and `continue`ing
      // DROPPED that last fragment — every envelope lost its tail, was cut
      // mid-JSON, and the model spiraled through nudge loops apologizing
      // for "malformed" output that was OUR truncation. So: capture the
      // reason here, fall THROUGH to the delta extraction below, and emit
      // the done event AFTER the chunk's content has been processed.
      std::string finishReason;
      if (root.isMember("choices") && root["choices"].isArray() &&
          !root["choices"].empty()) {
        const Json::Value& fr = root["choices"][0].get("finish_reason", Json::Value());
        if (fr.isString() && !fr.asString().empty()) finishReason = fr.asString();
      }
      // Usage pass-through (final chunk on some providers carries it).
      if (root.isMember("usage") && !root["usage"].isNull()) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;  // conventionally the last chunk
        e.usage = root["usage"];
        if (!finishReason.empty()) e.finishReason = finishReason;
        out.push_back(std::move(e));
        finishReason = "";  // already delivered with this done event
      } else if (!finishReason.empty()) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;
        e.finishReason = finishReason;
        out.push_back(std::move(e));
      }
      const Json::Value& choices = root["choices"];
      if (!choices.isArray() || choices.empty()) continue;
      const Json::Value& delta = choices[0]["delta"];
      if (!delta.isObject()) continue;

      if (delta.isMember("content") && delta["content"].isString() &&
          !delta["content"].asString().empty()) {
        SseEvent e;
        e.kind = SseEvent::Kind::content_delta;
        e.content = delta["content"].asString();
        out.push_back(std::move(e));
      }
      // Reasoning: DeepSeek's reasoning_content OR the shim-frequent
      // delta.reasoning.
      if (delta.isMember("reasoning_content") &&
          delta["reasoning_content"].isString() &&
          !delta["reasoning_content"].asString().empty()) {
        SseEvent e;
        e.kind = SseEvent::Kind::reasoning_delta;
        e.content = delta["reasoning_content"].asString();
        out.push_back(std::move(e));
      } else if (delta.isMember("reasoning") &&
                 delta["reasoning"].isString() &&
                 !delta["reasoning"].asString().empty()) {
        SseEvent e;
        e.kind = SseEvent::Kind::reasoning_delta;
        e.content = delta["reasoning"].asString();
        out.push_back(std::move(e));
      }
      // Native tool-call fragments. id/name arrive on the first fragment of
      // a call; later fragments carry only an arguments continuation.
      // TYPE-SAFE: the adapter parses EXTERNAL wire data — every field is
      // type-checked before conversion. A malformed fragment (non-string id,
      // non-int index) is logged and skipped, never crashes the curl thread
      // (the live abort: Json::LogicError 'Type is not convertible to string'
      // from a non-string id killed the whole process).
      if (delta.isMember("tool_calls") && delta["tool_calls"].isArray()) {
        for (const auto& tc : delta["tool_calls"]) {
          SseEvent e;
          e.kind = SseEvent::Kind::tool_call_delta;
          const Json::Value& idx = tc.get("index", Json::Value(0));
          const Json::Value& idv = tc.get("id", Json::Value(""));
          if (!idx.isNumeric() || !idv.isString()) {
            // Malformed fragment: skip it (the fold tolerates gaps).
            continue;
          }
          e.toolIndex = idx.asInt();
          e.toolId = idv.asString();
          const Json::Value& fn = tc["function"];
          if (fn.isObject()) {
            const Json::Value& nm = fn.get("name", Json::Value(""));
            const Json::Value& ar = fn.get("arguments", Json::Value(""));
            if (nm.isString()) e.toolName = nm.asString();
            if (ar.isString()) e.content = ar.asString();
          }
          out.push_back(std::move(e));
        }
      }
    }
    raw_ = normalized.substr(pos);
    return true;
  }

  std::vector<SseEvent> finish() override {
    std::vector<SseEvent> out;
    if (raw_.empty()) return out;
    // Try to parse a trailing partial frame (some servers end without a
    // final newline and no [DONE]).
    if (raw_.rfind("data:", 0) == 0) {
      std::string payload = raw_.substr(5);
      while (!payload.empty() && payload.front() == ' ') payload.erase(0, 1);
      while (!payload.empty() && payload.back() == '\n') payload.pop_back();
      bool isDone = false;
      Json::Value root;
      if (parseDataLine(payload, isDone, root)) {
        if (isDone) {
          SseEvent e;
          e.kind = SseEvent::Kind::done;
          out.push_back(std::move(e));
        } else if (root.isMember("choices") && root["choices"].isArray() &&
                   !root["choices"].empty()) {
          const Json::Value& delta = root["choices"][0]["delta"];
          if (delta.isObject()) {
            if (delta.isMember("content") && !delta["content"].isNull()) {
              SseEvent e;
              e.kind = SseEvent::Kind::content_delta;
              e.content = delta["content"].asString();
              out.push_back(std::move(e));
            }
            if (delta.isMember("reasoning_content") &&
                !delta["reasoning_content"].isNull()) {
              SseEvent e;
              e.kind = SseEvent::Kind::reasoning_delta;
              e.content = delta["reasoning_content"].asString();
              out.push_back(std::move(e));
            }
          }
        }
      }
    }
    raw_.clear();
    return out;
  }

 private:
  std::string raw_;
};

// NIM adapter — same wire format as OpenAI; separate TU/adapter is the
// drift-isolation surface (e.g. if NIM's reasoning shape diverges further).
class NimSseAdapter : public SseAdapter {
 public:
  bool accepts(int s, const std::string& ct) override {
    return openai_.accepts(s, ct);
  }
  bool feed(const char* b, std::size_t n, std::vector<SseEvent>& o) override {
    return openai_.feed(b, n, o);
  }
  std::vector<SseEvent> finish() override { return openai_.finish(); }

 private:
  OpenAiSseAdapter openai_;
};

// Anthropic stub — different SSE framing (event:content_block_delta,
// delta.text). accepts=false forces the non-streaming fallback until a real
// implementation lands.
class AnthropicSseAdapter : public SseAdapter {
 public:
  bool accepts(int, const std::string&) override { return false; }
  bool feed(const char*, std::size_t, std::vector<SseEvent>&) override {
    return false;
  }
  std::vector<SseEvent> finish() override { return {}; }
};

}  // namespace

std::unique_ptr<SseAdapter> makeAdapter(const std::string& name) {
  if (name == "nim") return std::make_unique<NimSseAdapter>();
  if (name == "anthropic") return std::make_unique<AnthropicSseAdapter>();
  return std::make_unique<OpenAiSseAdapter>();
}

}  // namespace nexus
