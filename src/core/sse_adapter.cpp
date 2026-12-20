#include "sse_adapter.h"

#include "core/json_util.h"

namespace nexus {

namespace {

/// The string value's bytes, or "" for a non-string (the adapter reads
/// EXTERNAL wire data — never assume a type).
inline std::string textOf(const rapidjson::Value& v) {
  if (!v.IsString()) return std::string();
  return std::string(v.GetString(), v.GetStringLength());
}

// Parse one `data:` payload. "[DONE]" sets isDone. Non-JSON payloads are
// skipped by returning false (caller just moves on).
bool parseDataLine(const std::string& payload, bool& isDone,
                   rapidjson::Document& out) {
  isDone = false;
  if (payload == "[DONE]") {
    isDone = true;
    return true;
  }
  return parseJson(payload, out);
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
      rapidjson::Document root;
      if (!parseDataLine(payload, isDone, root)) continue;
      if (isDone) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;
        out.push_back(std::move(e));
        continue;
      }
      if (!root.IsObject()) continue;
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
      if (root.HasMember("choices") && root["choices"].IsArray() &&
          !root["choices"].Empty()) {
        finishReason = getString(root["choices"][0], "finish_reason");
      }
      // Usage pass-through (final chunk on some providers carries it).
      if (root.HasMember("usage") && !root["usage"].IsNull()) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;  // conventionally the last chunk
        e.usage.CopyFrom(root["usage"], e.usage.GetAllocator());
        if (!finishReason.empty()) e.finishReason = finishReason;
        out.push_back(std::move(e));
        finishReason.clear();  // already delivered with this done event
      } else if (!finishReason.empty()) {
        SseEvent e;
        e.kind = SseEvent::Kind::done;
        e.finishReason = finishReason;
        out.push_back(std::move(e));
      }
      if (!root.HasMember("choices") || !root["choices"].IsArray() ||
          root["choices"].Empty())
        continue;
      const rapidjson::Value& choice = root["choices"][0];
      if (!choice.IsObject() || !choice.HasMember("delta")) continue;
      const rapidjson::Value& delta = choice["delta"];
      if (!delta.IsObject()) continue;

      if (delta.HasMember("content") && delta["content"].IsString() &&
          delta["content"].GetStringLength() > 0) {
        SseEvent e;
        e.kind = SseEvent::Kind::content_delta;
        e.content = textOf(delta["content"]);
        out.push_back(std::move(e));
      }
      // Reasoning: DeepSeek's reasoning_content OR the shim-frequent
      // delta.reasoning.
      if (delta.HasMember("reasoning_content") &&
          delta["reasoning_content"].IsString() &&
          delta["reasoning_content"].GetStringLength() > 0) {
        SseEvent e;
        e.kind = SseEvent::Kind::reasoning_delta;
        e.content = textOf(delta["reasoning_content"]);
        out.push_back(std::move(e));
      } else if (delta.HasMember("reasoning") && delta["reasoning"].IsString() &&
                 delta["reasoning"].GetStringLength() > 0) {
        SseEvent e;
        e.kind = SseEvent::Kind::reasoning_delta;
        e.content = textOf(delta["reasoning"]);
        out.push_back(std::move(e));
      }
      // Native tool-call fragments. id/name arrive on the first fragment of
      // a call; later fragments carry only an arguments continuation.
      // TYPE-SAFE: the adapter parses EXTERNAL wire data — every field is
      // type-checked before conversion. A malformed fragment (non-string id,
      // non-int index) is logged and skipped, never crashes the curl thread
      // (the live abort: a non-string id killed the whole process).
      if (delta.HasMember("tool_calls") && delta["tool_calls"].IsArray()) {
        for (const auto& tc : delta["tool_calls"].GetArray()) {
          if (!tc.IsObject()) continue;
          int index = 0;
          bool indexOk = true;
          auto it = tc.FindMember("index");
          if (it != tc.MemberEnd()) {
            if (it->value.IsNumber())
              index = it->value.GetInt();
            else
              indexOk = false;
          }
          std::string id;
          bool idOk = true;
          it = tc.FindMember("id");
          if (it != tc.MemberEnd()) {
            if (it->value.IsString())
              id = textOf(it->value);
            else
              idOk = false;
          }
          if (!indexOk || !idOk) {
            // Malformed fragment: skip it (the fold tolerates gaps).
            continue;
          }
          SseEvent e;
          e.kind = SseEvent::Kind::tool_call_delta;
          e.toolIndex = index;
          e.toolId = id;
          it = tc.FindMember("function");
          if (it != tc.MemberEnd() && it->value.IsObject()) {
            e.toolName = getString(it->value, "name");
            e.content = getString(it->value, "arguments");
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
      rapidjson::Document root;
      if (parseDataLine(payload, isDone, root)) {
        if (isDone) {
          SseEvent e;
          e.kind = SseEvent::Kind::done;
          out.push_back(std::move(e));
        } else if (root.IsObject() && root.HasMember("choices") &&
                   root["choices"].IsArray() && !root["choices"].Empty()) {
          const rapidjson::Value& choice = root["choices"][0];
          if (choice.IsObject() && choice.HasMember("delta")) {
            const rapidjson::Value& delta = choice["delta"];
            if (delta.IsObject()) {
              if (delta.HasMember("content") && delta["content"].IsString()) {
                SseEvent e;
                e.kind = SseEvent::Kind::content_delta;
                e.content = textOf(delta["content"]);
                out.push_back(std::move(e));
              }
              if (delta.HasMember("reasoning_content") &&
                  delta["reasoning_content"].IsString()) {
                SseEvent e;
                e.kind = SseEvent::Kind::reasoning_delta;
                e.content = textOf(delta["reasoning_content"]);
                out.push_back(std::move(e));
              }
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
