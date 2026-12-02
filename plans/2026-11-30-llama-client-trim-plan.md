# The llama_client trim — implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Cut `src/core/llama_client.{cpp,h}` from 5374 + 1185 lines to ~3600 + ~750 with identical behavior, by removing narration, collapsing duplicated helpers, deleting zero-caller API, and splitting the 1862-line `stepInflight`.

**Architecture:** Every code path survives. Two pure helpers become header-only (repo convention for unit-testable logic): `nexus::envelopeOf` (the one envelope writer) and `nexus::StallClock` (the one stall clock). The response-schema gate becomes header-only too, so the manual-envelope transport keeps a real test. The SSE finalizer stays in the `.cpp` (it needs the opaque `SseState`). `stepInflight` becomes a dispatcher over one private method per phase, same translation unit.

**Tech Stack:** C++17, libcurl, jsoncpp, CMake + Ninja, CTest.

**Spec:** `plans/2026-11-30-llama-client-trim-design.md`

## Global Constraints

- **Same behavior.** No wire payload, log line, envelope shape, retry/rotation rule, typed-log event name, or phase transition changes. The typed-log vocabulary (`turn/start`, `user/message`, `assistant/message`, `request/header`, `request/context`, `step/start`, `developer/message`, `tool/call`, `tool/result`) is a wire contract with the session fold — frozen.
- **Comment style:** Doxygen (`///` / `/** */`) for interfaces; `//` for inline rationale. New/edited doc comments are Doxygen only. Contract comments (thread-safety, lifetime, invariants) survive; incident narration does not.
- **Repo rule:** never modify `nexus-agent.db` or any production DB row. Not touched by this work.
- **Build rule:** always `-G Ninja` on a fresh configure; `cmake --build build` must print `ninja: no work to do.` when current.
- **Gate before commit:** `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` — all green.
- **Live-test:** the engine is the hot path for every turn; after Task 7, run the fake SSE server under `tmux` (`MODE=think` and `MODE=tool`) and eyeball the transcript before the final commit.
- `tests/test_subagent.cpp` takes ~290s and flaked once at baseline (passed on rerun). A single `subagent` failure is not necessarily a regression — re-run it once before investigating.
- Commit after every task. One task = one commit (plus its test files).

## Review Focus

Five failure modes this refactor could plausibly introduce; each is pinned by a test or a mechanical check below.

1. **A streaming provider that answers 200 with a non-SSE body** — the turn must still produce a reply via the one-shot plain retry, not an error. (Task 3 changes the SSE finalizer shared by both paths; Task 8's `MODE=tool` smoke covers it.)
2. **A stall where curl's `LOW_SPEED` aborts mid-stream** (HTTP 200 + `CURLE_OPERATION_TIMEDOUT`) — rotate exactly once, then an honest error; never a truncated reply reported as success. (Task 4 moves the clock; Task 8's smoke + a log assertion cover it.)
3. **A native-mode model that writes its tool call as text** — must reach the nudge path, never the envelope-validation path, and must never close the turn with the leak as the reply. (Task 7 moves the phase bodies; Task 8's `MODE=tool` smoke covers it.)
4. **A manual-envelope provider** (`send_native_tools: false`) returning a structurally valid but schema-invalid envelope — the valijson check must still reject it. (Task 2 pins it with a real test; Task 5's sweep must not delete the gate.)
5. **An operator cancel (Esc) with steers pending** — the turn stays open, the steers drain, the request re-arms. (Task 7 moves the cancel branch; a mechanical check asserts the drain-and-re-arm block moved intact.)

---

### Task 1: One envelope writer

**Files:**
- Create: `src/core/llama_envelope.h`
- Create: `tests/test_llama_envelope.cpp`
- Modify: `src/core/llama_client.cpp` (four producers)
- Modify: `tests/CMakeLists.txt` (register the test)

**Interfaces:**
- Consumes: nothing.
- Produces: `namespace nexus { std::string envelopeOf(const std::string& message); }` — header-only, inline. Returns the internal envelope `{"messages":[{"message":<message>}],"tool_calls":[]}` serialized compactly (`indentation` = `""`).

**Note:** the four producers are `makeErrorEnvelopeString` (cpp:277), `proseAsEnvelope` (cpp:1138), the `makeErrorEnvelope` lambda in `stepInflight` (cpp:3355), and the synth-fallback writer in `NudgePending` (cpp:5046-5052). All four emit the same JSON; `proseAsEnvelope` differs only in that it starts from `Json::Value env(Json::objectValue)` while the others start from a null value — jsoncpp promotes both to an object with identical key order.

- [ ] **Step 1: Write the failing test**

`tests/test_llama_envelope.cpp` — plain `main()` with asserts, no framework (repo rule):

```cpp
#include "core/llama_envelope.h"
#include <json/json.h>
#include <cassert>
#include <sstream>
#include <string>

int main() {
  // The envelope's shape is the internal contract between the engine and
  // every consumer (history, UI, the session fold).
  const std::string env = nexus::envelopeOf("hello");
  Json::Value v;
  std::istringstream is(env);
  std::string errs;
  assert(Json::parseFromStream(Json::CharReaderBuilder(), is, &v, &errs));
  assert(v.isObject());
  assert(v.isMember("messages") && v["messages"].isArray());
  assert(v["messages"].size() == 1);
  assert(v["messages"][0]["message"].asString() == "hello");
  assert(v.isMember("tool_calls") && v["tool_calls"].isArray());
  assert(v["tool_calls"].empty());
  // Compact serialization — no pretty-print whitespace on the wire.
  assert(env.find('\n') == std::string::npos);
  // An empty message is still a well-formed envelope.
  const std::string empty = nexus::envelopeOf("");
  assert(empty.find("tool_calls") != std::string::npos);
  return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_llama_envelope 2>&1 | tail -5`
Expected: compile error — `core/llama_envelope.h` does not exist.

- [ ] **Step 3: Create the header**

`src/core/llama_envelope.h`:

```cpp
#ifndef NEXUS_LLAMA_ENVELOPE_H
#define NEXUS_LLAMA_ENVELOPE_H

#include <json/json.h>
#include <string>

namespace nexus {

/// The internal reply envelope: {"messages":[{"message":<text>}],"tool_calls":[]}.
/// One writer for every producer — the error envelope, the native prose
/// final, and the nudge's synth fallback — so the shape is defined once.
///
/// Serialized compactly (no indentation) to match the wire format the
/// engine has always shipped.
inline std::string envelopeOf(const std::string& message) {
  Json::Value env(Json::objectValue);
  env["messages"] = Json::Value(Json::arrayValue);
  Json::Value m(Json::objectValue);
  m["message"] = message;
  env["messages"].append(m);
  env["tool_calls"] = Json::Value(Json::arrayValue);
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  return Json::writeString(wb, env);
}

}  // namespace nexus

#endif  // NEXUS_LLAMA_ENVELOPE_H
```

- [ ] **Step 4: Register and run the test**

In `tests/CMakeLists.txt` add:

```cmake
add_executable(test_llama_envelope EXCLUDE_FROM_ALL test_llama_envelope.cpp)
target_include_directories(test_llama_envelope PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_llama_envelope PRIVATE jsoncpp_lib)
add_test(NAME llama_envelope COMMAND test_llama_envelope)
```

Run: `cmake --build build --target test_llama_envelope && ctest --test-dir build -R llama_envelope --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Replace the four producers**

In `src/core/llama_client.cpp`:
- delete `makeErrorEnvelopeString` (cpp:277-287) and route its 8 call sites to `nexus::envelopeOf`;
- delete `proseAsEnvelope` (cpp:1138-1148) and route its one call site (cpp:4398) to `nexus::envelopeOf`;
- delete the `makeErrorEnvelope` lambda (cpp:3355-3363) and route its 14 call sites to `nexus::envelopeOf`;
- replace the synth-fallback writer (cpp:5046-5052) with `nexus::envelopeOf(rawForEnvelope)`.

Add `#include "core/llama_envelope.h"` to the include block. The `writerBuilder` local in `stepInflight` stays — it is still used for the native tool-call envelope at cpp:4346.

- [ ] **Step 6: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "llama_envelope|tools|subagent" --output-on-failure`
Expected: PASS (the `subagent` test takes ~290s).

- [ ] **Step 7: Commit**

```bash
git add src/core/llama_envelope.h tests/test_llama_envelope.cpp tests/CMakeLists.txt src/core/llama_client.cpp
git commit -m "refactor(llama_client): one envelope writer for every producer"
```

---

### Task 2: The response-schema gate becomes testable

**Files:**
- Create: `src/core/response_schema.h`
- Create: `tests/test_response_schema.cpp`
- Modify: `src/core/llama_client.cpp` (the gate moves out)
- Modify: `tests/CMakeLists.txt` (register the test)

**Interfaces:**
- Consumes: nothing.
- Produces: `namespace nexus { bool validateResponseAgainstSchema(const std::string& content, const Json::Value& responseFormat); }` — header-only, inline. Same semantics as today's static function: the structural check (non-empty `messages` array, `tool_calls` array present, at least one non-blank message OR a non-empty `tool_calls`) plus, when `HAVE_VALIJSON` is defined and the schema carries a `json_schema.schema` object, valijson validation against that schema.

**Why:** the manual-envelope transport depends on this gate, and the gate has zero direct coverage today — a refactor could delete it as "unused" (the originating review nearly did). This task gives it a test.

- [ ] **Step 1: Write the failing test**

`tests/test_response_schema.cpp`:

```cpp
#include "core/response_schema.h"
#include <json/json.h>
#include <cassert>
#include <string>

int main() {
  // The default response schema — the manual-envelope contract.
  const std::string schemaJson = R"({
    "type": "json_schema",
    "json_schema": {
      "name": "nexus_reply",
      "strict": true,
      "schema": {
        "type": "object",
        "additionalProperties": false,
        "properties": {
          "messages": {
            "type": "array",
            "items": {
              "type": "object",
              "additionalProperties": false,
              "properties": { "message": { "type": "string" } },
              "required": ["message"]
            }
          },
          "tool_calls": {
            "type": "array",
            "items": {
              "type": "object",
              "additionalProperties": false,
              "properties": {
                "id":        { "type": "string" },
                "name":      { "type": "string" },
                "arguments": { "type": "string" }
              },
              "required": ["id", "name", "arguments"]
            }
          }
        },
        "required": ["messages", "tool_calls"]
      }
    }
  })";
  Json::Value responseFormat;
  Json::CharReaderBuilder rb;
  std::string errs;
  assert(Json::parseFromStream(rb, std::istringstream(schemaJson), &responseFormat, &errs));

  // A well-formed envelope passes.
  assert(nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi"}],"tool_calls":[]})", responseFormat));
  // A tool-call-only envelope passes (no prose, but the agent is working).
  assert(nexus::validateResponseAgainstSchema(
      R"({"messages":[],"tool_calls":[{"id":"c1","name":"shell","arguments":"{}"}]})",
      responseFormat));
  // Structural failures never pass.
  assert(!nexus::validateResponseAgainstSchema("", responseFormat));
  assert(!nexus::validateResponseAgainstSchema("not json", responseFormat));
  assert(!nexus::validateResponseAgainstSchema("[]", responseFormat));
  assert(!nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"  "}],"tool_calls":[]})", responseFormat));

#ifdef HAVE_VALIJSON
  // Structurally valid, schema-INVALID: an extra member inside a message
  // (the schema sets additionalProperties:false). The valijson gate must
  // reject it — the structural check alone would accept it.
  assert(!nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi","extra":1}],"tool_calls":[]})",
      responseFormat));
#endif
  // With no schema, the structural check alone decides.
  assert(nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi","extra":1}],"tool_calls":[]})",
      Json::Value(Json::nullValue)));
  return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_response_schema 2>&1 | tail -5`
Expected: compile error — `core/response_schema.h` does not exist.

- [ ] **Step 3: Create the header**

`src/core/response_schema.h` — move `validateResponseAgainstSchema` out of `src/core/llama_client.cpp` (cpp:375-460) into this header, unchanged:

- the `structuralCheck` lambda becomes the header's own inline helper;
- the `#ifdef HAVE_VALIJSON` branch keeps its valijson includes, its schema extraction, its exception fallback to the structural check, and its `[llm-schema-validation]` log lines verbatim;
- the `#else` branch stays the structural check alone.

The header includes `<json/json.h>`, `<sstream>`, `<string>`, `core/logger.hpp`, and — under `#ifdef HAVE_VALIJSON` — the five valijson headers.

- [ ] **Step 4: Register and run the test**

In `tests/CMakeLists.txt` add:

```cmake
add_executable(test_response_schema EXCLUDE_FROM_ALL test_response_schema.cpp)
target_include_directories(test_response_schema PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_response_schema PRIVATE jsoncpp_lib)
if(HAVE_VALIJSON)
  target_compile_definitions(test_response_schema PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME response_schema COMMAND test_response_schema)
```

Run: `cmake --build build --target test_response_schema && ctest --test-dir build -R response_schema --output-on-failure`
Expected: PASS (with valijson present in this environment, the schema-invalid case is exercised).

- [ ] **Step 5: Point the engine at the header**

In `src/core/llama_client.cpp`: delete the static `validateResponseAgainstSchema` (cpp:367-460) and its valijson include block (cpp:37-44), add `#include "core/response_schema.h"`. The `isValidEnvelope` lambda (cpp:3368-3370) keeps calling it — now `nexus::validateResponseAgainstSchema`.

- [ ] **Step 6: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "response_schema|tools|subagent" --output-on-failure`
Expected: PASS.

- [ ] **Step 7: Commit**

```bash
git add src/core/response_schema.h tests/test_response_schema.cpp tests/CMakeLists.txt src/core/llama_client.cpp
git commit -m "refactor(llama_client): the response-schema gate moves to a tested header"
```

---

### Task 3: One SSE finalizer

**Files:**
- Modify: `src/core/llama_client.cpp` (`SseState` region + the sync and async SSE blocks)

**Interfaces:**
- Consumes: `SseState` (cpp-opaque), `synthesizeNonStreamingBody` (existing, cpp:202).
- Produces: a file-scope helper in `src/core/llama_client.cpp`:

```cpp
/// The verdict after a streaming attempt is flushed.
struct SseFinish {
  bool hardFail = false;       // the adapter hit a parse error
  bool adapterAccepts = false; // the adapter says the response is SSE-shaped
  bool gotDone = false;        // the stream carried its terminal frame
  std::string body;            // the synthesized non-streaming-shaped body
};

/// Flush the adapter's trailing frame, fold it into `s`, and report whether
/// the folded state is usable as the attempt's body.
/// `body` is filled unconditionally (the caller decides whether to use it).
SseFinish finishSseAttempt(SseState& s, CURL* easy, long httpCode);
```

- [ ] **Step 1: Extract the shared work**

In `src/core/llama_client.cpp`, add `SseFinish` + `finishSseAttempt` next to `synthesizeNonStreamingBody`. The body is exactly what both call sites do today: flush `s.adapter->finish()` through `foldSseEvent`, read `CURLINFO_CONTENT_TYPE`, ask `s.adapter->accepts((int)httpCode, ct ? ct : "")`, and synthesize the body with `synthesizeNonStreamingBody(s)`.

- [ ] **Step 2: Route the sync path through it**

The sync block (cpp:1591-1644) keeps its own predicate exactly:

```cpp
SseFinish f = finishSseAttempt(sse, curl, httpCode);
const bool usable = (curlRes == CURLE_OK) && httpCode == 200 && !f.hardFail &&
                    f.adapterAccepts;
```

and uses `f.body` when `usable`. The `transientHttp` branch and the non-streaming fallback stay where they are — they are the sync path's policy, not the helper's.

- [ ] **Step 3: Route the async path through it**

The async block (cpp:4097-4124) keeps its own predicate exactly:

```cpp
SseFinish f = finishSseAttempt(*s, req.easy, code);
const bool usable = !f.hardFail && f.adapterAccepts;
```

and uses `f.body` when `usable`. The `sseFallbackDone` latch and the `streamRequest = false` reset stay.

**Do not** unify the two predicates: the sync path requires `CURLE_OK`, the async path does not (its transport failures are handled in the `code == 0` branch). Unifying them would change behavior.

- [ ] **Step 4: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "sse_adapter|tools|subagent" --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/llama_client.cpp
git commit -m "refactor(llama_client): one SSE finalizer for the sync and async paths"
```

---

### Task 4: One stall clock + the cancel callback inlined

**Files:**
- Create: `src/core/stall_clock.h`
- Create: `tests/test_stall_clock.cpp`
- Modify: `src/core/llama_client.cpp` (`SseState`, `buildAndStartAttempt`, `appdataStallDeadlineMs`, `handleAppdataExpiry`, the zombie-stream bail)
- Modify: `tests/CMakeLists.txt` (register the test)

**Interfaces:**
- Consumes: nothing.
- Produces: `namespace nexus { struct StallClock {...}; }` — header-only:

```cpp
struct StallClock {
  long long budgetMs = 60000;                        // the silence budget
  std::chrono::steady_clock::time_point armedAt{};    // when the attempt went out
  std::chrono::steady_clock::time_point lastTouch{};  // the last byte/delta

  void arm(long long budgetMs, std::chrono::steady_clock::time_point now);
  void touch(std::chrono::steady_clock::time_point now);
  long long elapsedMs(std::chrono::steady_clock::time_point now) const;
  long long remainingMs(std::chrono::steady_clock::time_point now) const;  // >= 1
};
```

`elapsedMs` = `now - max(armedAt, lastTouch)`; `remainingMs` = `max(1, budgetMs - elapsedMs)` — the two today's readers compute inline.

- [ ] **Step 1: Write the failing test**

`tests/test_stall_clock.cpp`:

```cpp
#include "core/stall_clock.h"
#include <cassert>
#include <chrono>

int main() {
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::time_point{};
  nexus::StallClock c;
  c.arm(60000, t0);
  assert(c.budgetMs == 60000);
  assert(c.elapsedMs(t0) == 0);
  assert(c.remainingMs(t0) == 60000);
  // A touch resets the silence window — keepalives defeat the byte counter.
  const auto t1 = t0 + std::chrono::milliseconds(1000);
  c.touch(t1);
  assert(c.elapsedMs(t1) == 0);
  assert(c.elapsedMs(t0 + std::chrono::milliseconds(1500)) == 500);
  // The budget floors at 1ms so the reader never reports "expired" twice.
  const auto t2 = t0 + std::chrono::milliseconds(60001);
  assert(c.remainingMs(t2) == 1);
  return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_stall_clock 2>&1 | tail -5`
Expected: compile error — `core/stall_clock.h` does not exist.

- [ ] **Step 3: Create the header**

`src/core/stall_clock.h` — the struct exactly as specified above, with:

```cpp
inline void StallClock::arm(long long budgetMs, std::chrono::steady_clock::time_point now) {
  this->budgetMs = budgetMs;
  armedAt = now;
  lastTouch = now;
}
inline void StallClock::touch(std::chrono::steady_clock::time_point now) { lastTouch = now; }
inline long long StallClock::elapsedMs(std::chrono::steady_clock::time_point now) const {
  const auto last = std::max(armedAt, lastTouch);
  return std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
}
inline long long StallClock::remainingMs(std::chrono::steady_clock::time_point now) const {
  const long long remain = budgetMs - elapsedMs(now);
  return remain < 1 ? 1 : remain;
}
```

Include `<algorithm>`, `<chrono>`.

- [ ] **Step 4: Register and run the test**

In `tests/CMakeLists.txt` add:

```cmake
add_executable(test_stall_clock EXCLUDE_FROM_ALL test_stall_clock.cpp)
target_include_directories(test_stall_clock PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME stall_clock COMMAND test_stall_clock)
```

Run: `cmake --build build --target test_stall_clock && ctest --test-dir build -R stall_clock --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Move the clock into `SseState`**

In `src/core/llama_client.cpp`, replace `SseState`'s three loose fields (`armedAt`, `lastTouch`, `stallBudgetMs`) with one member `nexus::StallClock stall;`.

Update the four readers/writers:
- `SseWriteCallback` (cpp:185): `s->lastTouch = now;` → `s->stall.touch(now);`
- `buildAndStartAttempt` (cpp:1468-1471): arm the clock from the provider knob and derive curl's low-speed seconds from it:
  ```cpp
  req.sseState->stall.arm((long long)std::max(1, provider.stallTimeoutS) * 1000,
                           std::chrono::steady_clock::now());
  curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(req.easy, CURLOPT_LOW_SPEED_TIME,
                   (long)(req.sseState->stall.budgetMs / 1000));
  ```
  (the low-speed setopts move above the arm so the seconds come from the one budget; `budgetMs / 1000` is exact because the budget is always `seconds * 1000` with `seconds >= 1`).
- `appdataStallDeadlineMs` (cpp:2184-2190): `remain = r.sseState->stall.remainingMs(now)`.
- `handleAppdataExpiry` (cpp:2518-2523): `elapsed = r.sseState->stall.elapsedMs(now); budget = r.sseState->stall.budgetMs;`
- the zombie-stream bail (cpp:3837): `req.sseState->stall.budgetMs`.

- [ ] **Step 6: Inline the cancel callback**

Delete the file-scope `cancelProgressCallback` (cpp:251-255) and its anonymous namespace, and inline the callback at its one call site in `buildAndStartAttempt` (cpp:1289). curl's setopt is variadic, so the lambda must be converted to a function pointer explicitly (unary `+`) — a bare lambda would be passed as an object:

```cpp
  curl_easy_setopt(req.easy, CURLOPT_XFERINFOFUNCTION,
                   +[](void* self, curl_off_t, curl_off_t, curl_off_t,
                      curl_off_t) -> int {
                     auto* me = static_cast<LlamaClient*>(self);
                     return me && me->isCancelRequested() ? 1 : 0;
                   });
  curl_easy_setopt(req.easy, CURLOPT_XFERINFODATA, this);
```

- [ ] **Step 7: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "stall_clock|tools|subagent" --output-on-failure`
Expected: PASS.

- [ ] **Step 8: Commit**

```bash
git add src/core/stall_clock.h tests/test_stall_clock.cpp tests/CMakeLists.txt src/core/llama_client.cpp
git commit -m "refactor(llama_client): one stall clock, the cancel callback inlined"
```

---

### Task 5: Delete the dead API and the unobserved rate limiter

**Files:**
- Modify: `src/core/llama_client.h` (the declarations)
- Modify: `src/core/llama_client.cpp` (the definitions, the `rateLimiter_` member, the `init()` setup, the `noteUsage_` feed)
- Modify: `src/agent.h` (`Agent::setTemperature`)
- Delete: `src/core/llm_rate_limiter.h`, `src/core/llm_rate_limiter.cpp`
- Modify: `CMakeLists.txt` (drop the module)
- Modify: `tests/CMakeLists.txt` (drop the module from both test targets)
- Modify: `AGENTS.md` (drop the module from the architecture map)

**Interfaces:**
- Consumes: nothing.
- Produces: no new interfaces. The public surface shrinks by 38 methods; `compactedHistorySummary` becomes private.

- [ ] **Step 1: Prove the sweep (before deleting)**

Run, for each name in the list below, a grep over `src/` and `tests/` excluding `src/core/llama_client.*`:

```bash
for f in addApiKey removeApiKey listApiKeys apiKeyCount clearApiKeys \
         addProvider removeProviderByIndex removeProviderByName listProviders providerCount \
         listSchemas clearSchema getReservedContextTokens \
         setRateLimiterConfig getRateLimiterConfig getRateLimitStatus resetRateLimiter \
         setApiKey setApiUrl getApiKey getApiUrl getConfig getSystemPrompt \
         setTopP setTopK setMaxTokens setPresencePenalty setRepetitionPenalty \
         setFrequencyPenalty setSeed setTemperature getTemperature getTopP getTopK \
         getMaxTokens memoryInjectionEnabled; do
  echo "$f: $(grep -rn "\b$f\b" src/ tests/ --include=*.cpp --include=*.h \
    | grep -v 'src/core/llama_client' | wc -l)"
done
```

Expected: every count is `0`. **If any count is non-zero, stop and report it** — a live caller means the method stays.

`setTemperature` is the one exception to check by hand: `src/agent.h:223` calls it, but `Agent::setTemperature` itself has no caller — delete both.

- [ ] **Step 2: Delete the declarations and definitions**

Remove from `src/core/llama_client.h` and `src/core/llama_client.cpp` the 38 methods listed in Step 1, plus:
- the `currentSchema_` member (write-only after `clearSchema` goes);
- the `rateLimiter_` member and its `#include "llm_rate_limiter.h"`;
- the `LLMRateLimiter::Config rateConfig` block in `init()` (cpp:712-720);
- the `rateLimiter_->handleRateLimitResponse(...)` call in `performWithRotation` (cpp:1669-1678);
- the `rateLimiter_->recordUsage(tokenUsage)` call in `noteUsage_` (cpp:1899-1905) — keep the `usageTotals_` update that follows it, which is what the status bar reads.

Move `compactedHistorySummary` from the public block to the private block (it is called only from `compactSurface`, cpp:3097).

Move `turnActive` — it stays **public**: `tests/test_subagent.cpp` drives it.

Delete `Agent::setTemperature` from `src/agent.h`.

- [ ] **Step 3: Delete the rate limiter module**

```bash
git rm src/core/llm_rate_limiter.h src/core/llm_rate_limiter.cpp
```

- [ ] **Step 4: Drop the CMake entries**

- `CMakeLists.txt`: remove `src/core/llm_rate_limiter.cpp` from the agent target's sources.
- `tests/CMakeLists.txt`: remove `../src/core/llm_rate_limiter.cpp` from both targets (the `test_tools` and `test_subagent` source lists).

- [ ] **Step 5: Update the architecture map**

In `AGENTS.md`, delete the `llm_rate_limiter.*` line from the `src/core/` block. Do not touch any other line of `AGENTS.md`.

- [ ] **Step 6: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "response_schema|tools|subagent" --output-on-failure`
Expected: PASS. The `response_schema` test still passes — the gate was not touched.

- [ ] **Step 7: Commit**

```bash
git add -A src/core/llama_client.h src/core/llama_client.cpp src/agent.h \
  src/core/llm_rate_limiter.h src/core/llm_rate_limiter.cpp \
  CMakeLists.txt tests/CMakeLists.txt AGENTS.md
git commit -m "refactor(llama_client): delete the zero-caller API and the unobserved rate limiter"
```

---

### Task 6: The comment diet

**Files:**
- Modify: `src/core/llama_client.cpp` (the narration)
- Modify: `src/core/llama_client.h` (the narration + stale refs)

**Interfaces:**
- Consumes: nothing.
- Produces: no interface change. The comment volume drops from 1579 + 724 lines to ~650 + ~450.

- [ ] **Step 1: Write the keep/delete rule**

Keep, in Doxygen form: the public-API contract, the thread-safety statement, the lifetime/ownership statement, the invariant that is not visible from the code, and the wire vocabulary.

Delete: incident narration ("the live 2026-09-28 run", "the 16m33s hang", "the 08:20 kimi-k3 stall"), the post-mortems, the "why we tried X first" history, and every pointer to code that no longer exists.

- [ ] **Step 2: Delete the stale pointers**

Every reference to the deleted `generate()` function and every stale line-number pointer (`generate():1281`, `llama_client.cpp:1098`, `Mirrors generate():...`) goes. There are 27 `generate()` references in the `.cpp` and 15 in the `.h`. Replace the ones that carry a live invariant with the invariant itself (one line, no line numbers); drop the rest.

- [ ] **Step 3: Sweep the `.cpp`, section by section**

Work top to bottom: the header region, `SseState`, the helpers, the setter block, `init`, `buildAndStartAttempt`, `performWithRotation`, the compaction block, the dispatch loop, `stepInflight`, `emitReplyAndLog`. After each section, `cmake --build build` must still succeed.

Keep these specific invariants (condensed to one line each — they are the ones a future edit can silently break):

- the re-arm contract: a phase that re-arms returns `true`; `BuildingBody + return false` parks the request until the dispatch loop's kick;
- the streaming fallback is one-shot per request (`sseFallbackDone`);
- the appdata watchdog exists because keepalives defeat curl's low-speed counter;
- the sync path's non-streaming fallback is per-attempt, the async path's is per-request;
- a 200 ends the retry storm (the budget bounds continuous 429/5xx, not the turn's lifetime);
- the retry budget's wall clock starts at the first retryable response;
- the tool loop's body-size cap is the secondary `bad_alloc` guard behind `MAX_TOOL_ITERATIONS`;
- the compaction gate runs before every request that ships a prompt;
- the typed-log events are the record; the legacy `conversation_history` table is an archive only.

- [ ] **Step 4: Sweep the `.h`**

The header is 61% comment. Keep the public contract comments (they are the interface documentation `AGENTS.md` requires) and delete the narration and the stale `generate()` references. The `InflightRequest` member comments stay but shrink to the field's contract.

- [ ] **Step 5: Verify the build and the suite**

Run: `cmake --build build && ctest --test-dir build -R "tools|subagent" --output-on-failure`
Expected: PASS.

- [ ] **Step 6: Measure**

Run:

```bash
wc -l src/core/llama_client.cpp src/core/llama_client.h
python3 - <<'PY'
import re
for f in ['src/core/llama_client.cpp','src/core/llama_client.h']:
    lines=open(f).read().split('\n')
    comment=0; in_block=False
    for l in lines:
        s=l.strip()
        if in_block:
            comment+=1
            if '*/' in s: in_block=False
            continue
        if s.startswith('/*'):
            comment+=1
            if '*/' not in s: in_block=True
            continue
        if s.startswith('//'): comment+=1
    print(f, 'total', len(lines), 'comment', comment)
PY
```

Expected: the `.cpp` comment count is well under 900 (from 1579) and the `.h` under 500 (from 724). Report the numbers in the commit message.

- [ ] **Step 7: Commit**

```bash
git add src/core/llama_client.cpp src/core/llama_client.h
git commit -m "refactor(llama_client): retire the incident narration, keep the contracts"
```

---

### Task 7: Split `stepInflight` into per-phase methods

**Files:**
- Modify: `src/core/llama_client.h` (the private method declarations)
- Modify: `src/core/llama_client.cpp` (the bodies)

**Interfaces:**
- Consumes: `InflightRequest` (the private nested struct, unchanged), `SseState` (cpp-opaque, unchanged).
- Produces: seven private methods on `LlamaClient`:

```cpp
  bool stepBuildingBody(InflightRequest& req);
  bool stepInflightHttp(InflightRequest& req);
  bool stepParsingReply(InflightRequest& req);
  bool stepToolCallPending(InflightRequest& req);
  bool stepNudgePending(InflightRequest& req);
  bool stepAwaitingRetryBackoff(InflightRequest& req);
  int drainSteers(InflightRequest& req, Json::Value& msgs,
                  std::vector<long long>* ids, long long* anchor);
```

- [ ] **Step 1: Extract `drainSteers`**

The `drainSteers` lambda (cpp:3385-3421) becomes the private method above. It uses `steerQueue_`, `steerMutex_`, `appendEvent`, `surfacePayload`, `emitSteerEcho`, `req.sessionIdSnap` — all members. The body moves unchanged; the lambda's capture list becomes nothing (it captured `this` implicitly).

- [ ] **Step 2: Extract the per-phase methods**

Move each `case` body of `stepInflight` into its method, unchanged. `stepInflight` becomes:

```cpp
bool LlamaClient::stepInflight(InflightRequest& req) {
  switch (req.phase) {
    case InflightPhase::BuildingBody:        return stepBuildingBody(req);
    case InflightPhase::InflightHTTP:        return stepInflightHttp(req);
    case InflightPhase::ParsingReply:        return stepParsingReply(req);
    case InflightPhase::ToolCallPending:     return stepToolCallPending(req);
    case InflightPhase::NudgePending:        return stepNudgePending(req);
    case InflightPhase::AwaitingRetryBackoff:return stepAwaitingRetryBackoff(req);
    case InflightPhase::Done:                return false;
  }
  return false;  // unreachable; silences -Wreturn-type
}
```

The locals that the case bodies share become locals of the method that owns them:
- `writerBuilder` / `readerBuilder` — `writerBuilder` is used by the native tool-call envelope writer in `stepParsingReply`; `readerBuilder` is used by `stepNudgePending`. Each method declares its own.
- `isValidEnvelope` (cpp:3368-3370) — a file-scope helper in the `.cpp`:
  ```cpp
  bool isValidEnvelope(const std::string& content, const Json::Value& responseFormat);
  ```
  delegating to `nexus::validateResponseAgainstSchema`.

**Watch the recursion:** `stepInflight` is called recursively from the `InflightHTTP` and `ParsingReply` branches to run the next phase in-stride. In the split, those calls stay `return stepInflight(req);` — the dispatcher is still the entry point, so the recursion is unchanged.

- [ ] **Step 3: Check the `req.phase` transitions**

Every `req.phase = ...` assignment and every `return true/false` moves with its case body. The `return true` contract ("the caller re-adds the easy handle to `multi`") and the `return false` contract ("the request is parked; the dispatch loop re-arms it") must not change in any branch.

- [ ] **Step 4: Assert the cancel branch moved intact**

The cancel branch (the `code == 0` + `isCancelRequested()` block) carries the "a turn never ends with unconsumed steers" contract. After the split, assert it is still whole in `stepInflightHttp`:

```bash
grep -n "kept open: drained" src/core/llama_client.cpp
grep -n "resetCancel();" src/core/llama_client.cpp
grep -n "req.phase = InflightPhase::BuildingBody;" src/core/llama_client.cpp
```

Expected: all three still present, and the "kept open: drained" line sits inside `stepInflightHttp` (between its definition and the next method's definition).

- [ ] **Step 5: Build and run the suite**

Run: `cmake --build build && ctest --test-dir build -R "tools|subagent" --output-on-failure`
Expected: PASS.

- [ ] **Step 6: Measure**

Run a python scan over `src/core/llama_client.cpp` printing the line span of each `LlamaClient::` definition.
Expected: no function over ~400 lines (`stepParsingReply` and `stepToolCallPending` are the largest at ~300 each).

- [ ] **Step 7: Commit**

```bash
git add src/core/llama_client.h src/core/llama_client.cpp
git commit -m "refactor(llama_client): split stepInflight into per-phase methods"
```

---

### Task 8: The full gate, the live smoke, and the ledger

**Files:**
- Create: `.superpowers/sdd/2026-11-30-llama-client-trim-plan/progress.md`
- Modify: `plans/2026-11-30-llama-client-trim-design.md` (the outcome line)

**Interfaces:**
- Consumes: every prior task.
- Produces: the verification record.

- [ ] **Step 1: The clean gate**

```bash
cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build
```

Expected: all tests pass. The `subagent` test takes ~290s; re-run it once if it fails alone.

- [ ] **Step 2: The caller sweep, re-run**

Re-run the Step 1 sweep from Task 5. Expected: every count is still `0` (no new caller appeared).

- [ ] **Step 3: The live smoke**

Check `scripts/loadtest/fake_sse_server.py --help` for its real interface, then run it under `tmux`, point a loadtest config at it, start `nexus-agent`, send a prompt, and capture the pane.

Expected in `MODE=think`: the live thinking header appears, the reasoning body streams, the settled reply lands, the status bar shows a token count.
Expected in `MODE=tool`: the tool gutter rows appear (start + result), the tool result is formatted, and the final reply lands.

This is the check that the SSE finalizer (Task 3), the stall clock (Task 4), and the phase split (Task 7) did not break the live path.

- [ ] **Step 4: The ledger**

Write `.superpowers/sdd/2026-11-30-llama-client-trim-plan/progress.md` — one line per task: what changed, the commit sha, the verification result, and the before/after line counts.

- [ ] **Step 5: The final report**

```bash
git log --oneline master..HEAD
wc -l src/core/llama_client.cpp src/core/llama_client.h
git diff --stat master...HEAD
```

Report: the before/after line counts, the comment counts, the number of removed public methods, and the gate result.

- [ ] **Step 6: Commit**

```bash
git add -A .superpowers/sdd/2026-11-30-llama-client-trim-plan/progress.md \
  plans/2026-11-30-llama-client-trim-design.md
git commit -m "docs: the llama_client trim — the ledger and the outcome"
```
