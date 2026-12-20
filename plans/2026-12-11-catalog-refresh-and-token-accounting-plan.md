# Catalog Refresh + Token Accounting Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the model-catalog refresh actually succeed instead of burning a 20 s
synchronous startup stall, and make the output-budget clamp count the prompt it
really ships.

**Architecture:** Two independent fixes in the request's startup path. (1) The
models.dev fetch is broken by payload size: the catalog grew to ~6.9 MB, the
fetch never asks for compression, and `CURLOPT_TIMEOUT 20L` truncates every
transfer on a ~69 KB/s link — so the refresh ALWAYS fails, the 7-day stale rule
fires on every boot, and the synchronous startup call burns the full timeout.
The fix mirrors opencode's catalog service: request gzip, speak ETag
(`If-None-Match` → 304 means "unchanged"), and refresh OFF the boot path. (2)
The clamp's prompt estimate counts only message `content` strings, so it
under-counts the wire body by ~13% (measured: estimate 113,105 vs provider
127,756) and over-allocates the output budget by the same margin. The fix
estimates from the bytes that actually go on the wire.

**Tech Stack:** C++17, libcurl, RapidJSON (vendored), plain-assert CTest binaries.

**Spec:** This plan. Root-cause evidence:
`plans/reference-notes/catalog-refresh-stall.md`,
`plans/reference-notes/token-accounting-clamp-gap.md`.

## Global Constraints

- **No commits** without explicit operator instruction; the operator's
  uncommitted tree stays unstaged and intact.
- **Never write to `nexus-agent.db`** (production history). Read-only via
  `file:nexus-agent.db?mode=ro`.
- **RapidJSON only** — no jsoncpp, no `Json::Value` in any new interface.
- **Tests are offline**: no outbound network; a loopback peer on 127.0.0.1 only.
- **Doxygen-style doc comments** (`///` members, `/** */` banners) for new/edited
  interface docs; inline `//` rationale is fine.
- **A new thread must document its lifetime + join contract** and must not
  touch the actor mailbox or the UI.
- **The live agent (PID 21077) edits this same tree**: keep edits to files it
  is not working on (`src/core/model_catalog.*`, `src/agent.cpp`), and re-read
  any file before editing it.

## Review Focus

- A 304 response must be treated as SUCCESS (the catalog is unchanged), not as
  a parse failure — the current code never checks the HTTP status at all.
- A non-200/non-304 status must fail with an honest error and MUST NOT clobber
  the in-memory catalog.
- The startup must not block on the network: the TUI must appear immediately.
- A cache write interrupted by process exit must not leave a truncated cache
  file (write to a temp file, then rename).
- The clamp must not shrink the output budget when the prompt estimate is
  already accounted for — and must NOT under-count the assistant messages'
  `tool_calls` arguments (the measured 13% gap).
- Binary bytes in a tool result must never enter the model context (the live
  422 trigger was raw ELF bytes inside a `shell` stderr).

---

### Task 1: The catalog fetch speaks gzip + ETag

**Files:**
- Modify: `src/core/model_catalog.h` (cache-file docs; the etag field)
- Modify: `src/core/model_catalog.cpp` (`catalogRefresh`)
- Test: `tests/test_model_catalog.cpp`

**Interfaces:**
- Consumes: `bool catalogRefresh(const std::string& cachePath, std::string* errOut, const std::string& urlOverride)` (unchanged signature).
- Produces: the cache file gains an optional `"etag"` member; `catalogRefresh`
  sends `If-None-Match` when the loaded cache carries one, accepts HTTP 304 as
  success, and writes the cache atomically (temp file + rename).

- [ ] **Step 1: Write the failing tests** — a loopback HTTP peer in
  `tests/test_model_catalog.cpp` (127.0.0.1, ephemeral port, torn down by the
  test) that records the request headers and replies with a chosen status:
  1. the request carries `Accept-Encoding: gzip`;
  2. when the cache file holds `"etag": "abc"`, the request carries
     `If-None-Match: abc`;
  3. a gzip-encoded 200 body is decoded and parsed (the entry resolves);
  4. a 304 leaves the loaded entries intact, returns true, and keeps the etag
     in the cache file;
  5. a 500 fails with an error naming the status and leaves the in-memory
     catalog untouched.
- [ ] **Step 2: Run the test to verify it fails** —
  `cmake --build build-cat --target test_model_catalog && ./build-cat/tests/test_model_catalog`
  → Expected: FAIL on (1) no `Accept-Encoding`, (2) no `If-None-Match`,
  (4) 304 → "models.dev JSON parse failed".
- [ ] **Step 3: Implement** in `catalogRefresh`:
  `curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip")`; read the cached
  etag (under the mutex) and set `CURLOPT_HTTPHEADER` `If-None-Match: <etag>`
  when present; capture the response etag via `CURLINFO_ETAG`; branch on the
  status: 304 → keep the entries, bump `fetched_at`, rewrite the cache with the
  etag, return true; 200 → parse as today; anything else → `errOut` =
  `"models.dev HTTP <code>"`, return false, in-memory catalog untouched.
  `writeCache` writes `<path>.tmp` then `rename()`s it into place.
- [ ] **Step 4: Run the test to verify it passes** — same command → PASS.
- [ ] **Step 5: Persist the etag** — `catalogLoad` reads the optional `etag`
  member into the catalog state; `writeCache` writes it back.

### Task 2: The startup refresh leaves the boot path

**Files:**
- Modify: `src/core/model_catalog.h` (declare `catalogRefreshAsync`)
- Modify: `src/core/model_catalog.cpp` (implement it; single-flight)
- Modify: `src/agent.cpp` (the startup call site)
- Test: `tests/test_model_catalog.cpp`

**Interfaces:**
- Produces: `void catalogRefreshAsync(const std::string& cachePath)` — kicks
  one background refresh and returns immediately. A second call while a
  refresh is in flight is a no-op (single-flight). Thread contract: detached,
  touches only the mutex-guarded catalog state and the cache file (atomic
  rename); no mailbox, no UI, no callback into the agent.

- [ ] **Step 1: Write the failing test** — with a loopback peer that delays
  ~1.5 s before replying, `catalogRefreshAsync` must return in well under
  1 s, and the catalog must contain the peer's entry once the reply lands
  (bounded poll, ≤ 10 s).
- [ ] **Step 2: Verify RED** — the symbol does not exist / the boot path still
  blocks.
- [ ] **Step 3: Implement** `catalogRefreshAsync` (a detached `std::thread`
  that calls `catalogRefresh`, guarded by an in-flight flag) and change
  `src/agent.cpp` to call it instead of the synchronous `catalogRefresh`; log
  the outcome (INFO on success, WARN with the error on failure) instead of
  discarding it.
- [ ] **Step 4: Verify GREEN** — the test passes; the startup log shows the
  refresh starting in the background rather than a 20 s gap.

### Task 3: The clamp counts the prompt it really ships

**Files:**
- Modify: `src/core/build_request_body.h` (the estimate helper)
- Modify: `src/core/llama_client.cpp` (the clamp's prompt estimate)
- Test: `tests/test_build_request_body.cpp`

**Interfaces:**
- Produces: `int estimateWirePromptTokens(const std::string& wireBody)` — the
  prompt estimate derived from the exact bytes of the request body.

- [ ] **Step 1: Write the failing test** — a request whose assistant messages
  carry `tool_calls` with large `arguments`: the estimate derived from the
  wire body must be within 5% of `body.size()/4` and MUST exceed the
  content-only estimate by the size of those arguments.
- [ ] **Step 2: Verify RED** — the content-only estimate under-counts.
- [ ] **Step 3: Implement** — in `llama_client.cpp`, serialize the body BEFORE
  the clamp, estimate the prompt from the serialized bytes, clamp, and
  re-serialize only when the clamp actually changed `max_tokens`.
- [ ] **Step 4: Verify GREEN** — the test passes and the live log's
  "prompt ~N tokens" line tracks `body_len/4`.

### Task 4: Binary tool output never enters the model context

**Files:**
- Modify: `src/tools/plugins/tool_shell.cpp` (the stdout/stderr envelope)
- Test: `tests/test_tools.cpp` (or a focused probe binary)

**Interfaces:**
- Consumes: the content-decided binary rule already used by `read_file` /
  `grep` (a NUL byte in the leading chunk means not-text).
- Produces: a `shell` result whose stdout/stderr carries binary bytes is
  replaced by an honest marker (never the raw bytes).

- [ ] **Step 1: Write the failing test** — a `shell` invocation whose stderr
  contains ELF bytes must NOT return those bytes in the tool result.
- [ ] **Step 2: Verify RED** — the raw bytes come back today.
- [ ] **Step 3: Implement** — detect binary in the captured streams and emit a
  marker naming the stream and the byte count.
- [ ] **Step 4: Verify GREEN** — the test passes.

### Task 5: Durable notes + the gate

- [ ] **Step 1:** Write `plans/reference-notes/catalog-refresh-stall.md` and
  `plans/reference-notes/token-accounting-clamp-gap.md` (the measurements, the
  root cause, the fix, the reference implementation compared).
- [ ] **Step 2:** Run the full gate:
  `cmake --build build-cat --clean-first --target tests && cmake --build build-cat && ctest --test-dir build-cat --output-on-failure`.
- [ ] **Step 3:** Rebuild the tracked plugin binaries when plugin sources change
  (`tools/lib/libtool_*.so`, 19 files) and verify they are byte-identical to
  the build tree's copies.
- [ ] **Step 4:** Report the findings. **No commit.**
