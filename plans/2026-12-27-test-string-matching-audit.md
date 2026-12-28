# Test audit — ELIMINATE STRING MATCHING (operator directive, 2026-12-27)

**Directive:** "WE ARE NOT SUPPOSED TO BE USING FRAGILE FLAKEY STRING MATCHING" —
audit ALL tests, eliminate string matching. "THIS VERIFIES-NOTHING." NO PUSH until
the operator says so (git-rule memory, third revision).

**The standing rule it enforces:** assertions read STRUCTURE — parse the payload,
read the member, compare the VALUE (exact equality / parsed numbers / enum fields).
Substring searches over prose, markers, or wire text prove nothing: a reworded
string breaks them, a matching string proves the wrong thing, and they hide real
regressions behind cosmetics.

## Inventory (`grep -rc std::string::npos tests/` — 2026-12-27)

42 files, ~480 occurrences. Counts (file: npos occurrences):

test_subagent 85 · test_tools 52 · test_context_compaction 40 · test_memory_capture
37 · test_job_registry 32 · test_tool_output 31 · test_memory_store 24 ·
test_mcp_client 16 · test_memory_condense_apply 15 · test_skill_manager 11 ·
test_request_shape 10 · test_model_catalog 10 · test_memory_condense 10 ·
test_seed_snapshot 9 · test_session_export 8 · test_tool_call_parse 7 ·
test_steer_error_close 6 · test_length_cut 6 · test_compaction_banner 6 ·
test_transcript_layout 5 · test_build_request_body 5 · test_web_policy 4 ·
test_mini_highlight 4 · test_mcp_server 4 · test_mb_part 4 · test_json_repair 4 ·
test_tool_abi_atomic 3 · test_session_projection 3 · test_job_notice 3 ·
test_config_role_models 3 · test_compaction_summary 3 · test_assistant_reply 3 ·
test_tool_loop_cap 2 · test_steer_rearm 2 · test_provider_reservation 2 ·
test_lane_input 2 · test_config_browser 2 · and 6 files with 1 each.
46 files are already clean (0 occurrences).

## Classification rules (applied per occurrence)

- **A — ASSERTION violation** (`CHECK(x.find("prose/marker") != npos)` over a
  result, body, wire, or notice): FIX — parse the payload (JSON → member reads /
  exact equality; text → extract-and-compare against the EXACT expected value or
  read the structured source the data came from).
- **B — fixture protocol parsing** (fake HTTP servers splitting headers on
  `\r\n\r\n`, SSE line framing, `expect: 100-continue` handling — e.g.
  test_model_catalog's server fixture, test_subagent's :349-369/:503-545 request
  readers): KEEP — that is parsing a protocol, not asserting on it.
- **C — text-is-the-deliverable contracts** (the compaction prompt, the
  system prompt, catalog descriptions): **NO content assertions at all —
  not substring finds, NOT even exact equality over prose literals** (the
  operator, 2026-12-27: "YOU CANT ASSERT A TEXT MATCH" — equality over a
  sentence is still text matching). The contract is verified BEHAVIORALLY:
  the engine's own gates are the structural oracles (a compaction/summary
  event exists ONLY for a validation-passing summary ✓; the fixture→
  recorded fidelity is exact VALUE equality — input→output ✓).
- **D — extraction for a later structural assert** (finding a spill path in a
  body, then parsing): prefer the STRUCTURED source (the registry/JobSettle
  field, the envelope member) over digging text out; when the text IS the only
  carrier, extract by exact delimiters and PARSE what comes out.
- **E — absence checks** (`find(marker) == npos`): restructure — assert the
  parsed member is absent / the exact value differs / the heading set lacks it.

## Remediation tasks (file groups; each: fix → build target → run → gate → commit)

- [ ] **Group 1 — the wire/request family** (JSON wire bodies; the natural fit):
  test_build_request_body (5 — the float-precision pins: PARSE the wire, compare
  the NUMBERS, assert the bad values are ABSENT from the parsed doc),
  test_request_shape (10), test_assistant_reply (3), test_sse_state (1).
- [ ] **Group 2 — the job family**: test_job_registry (32 — the notice-body
  finds → assert the JobSettle STRUCT fields (status enum, spillPath, tails by
  exact equality) + the delivery LINE parsed as JSON; test_job_notice (3).
- [ ] **Group 3 — the tool family**: test_tools (52 — envelope finds → parse +
  member reads; the suite already parses in places — finish the migration).
- [ ] **Group 4 — subagent** (85 — the biggest: body.find finds → the ChildResult
  fields + parsed lines; the fake-server HTTP parsing STAYS (Category B)).
- [ ] **Group 5 — compaction prompt** (40 — Category C: heading-SET extraction
  for the template sections; the checkpoint framing pins → parse the tags;
  the system-prompt pins → the same structural extraction).
- [ ] **Group 6 — the memory family**: test_memory_capture (37), test_memory_store
  (24), test_memory_condense (10), test_memory_condense_apply (15),
  test_seed_snapshot (9).
- [ ] **Group 7 — the output/render family**: test_tool_output (31), test_length_cut
  (6), test_compaction_banner (6), test_mini_highlight (4), test_mb_part (4),
  test_transcript_layout (5), test_wrap_spans (1), test_compaction_summary (3).
- [ ] **Group 8 — the rest**: test_mcp_client (16), test_skill_manager (11),
  test_model_catalog (10 — Category B server fixture vs assertion finds),
  test_session_export (8), test_tool_call_parse (7), test_steer_error_close (6),
  test_web_policy (4), test_mcp_server (4), test_json_repair (4),
  test_tool_abi_atomic (3), test_session_projection (3), test_config_role_models
  (3), test_tool_loop_cap (2), test_steer_rearm (2), test_provider_reservation (2),
  test_lane_input (2), test_config_browser (2), and the 1-occurrence files.

## Commit policy

Each group commits after its gate is green (the session's established discipline:
green + gated → committed; NO PUSH — the operator holds that word). The audit
document itself commits with Group 1.

## Done criteria

`grep -rc "std::string::npos" tests/` shows ONLY Category B lines (fixture
protocol parsing) — every assertion reads parsed structure or exact values — and
the full clean gate is green.