# Test audit — ELIMINATE STRING MATCHING (operator directive, 2026-12-27)

**THE GOVERNING RULE (operator-quoted Google testing guidance, 2026-12-27):**
"Remove every .find(...) != std::string::npos check in the test suite. Do not
validate serialized output or structs using substring searches. Instead,
parse/deserialize the output into its C++ type (or inspect the returned
struct/fields directly) and assert exact equality (==) on each field and
container size."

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

- [x] **Group 1 — the wire/request family** (JSON wire bodies; the natural fit):
  test_build_request_body (5 — the float-precision pins: PARSE the wire, compare
  the NUMBERS, assert the bad values are ABSENT from the parsed doc),
  test_request_shape (10), test_assistant_reply (3), test_sse_state (1).
  (DONE 2026-12-27 — 19 occurrences eliminated, all 4 targets green: wire pins →
  PARSED numeric equality (a widened float32 IS a different double ✓); the
  messageText/requestShapeSummary formatter outputs → EXACT value equality
  against fixture-derived expectations ✓; reasoning_content → HasMember on the
  parsed wire ✓; the sse synthesized body → parsed choices[0].message.content
  equality ✓; the one-line wire invariant → control-character scan (a FORMAT
  invariant — no content semantics ✓).)
- [x] **Group 2 — the job family**: test_job_registry (32 — per the governing
  rule: inspect the RETURNED STRUCT directly — the JobSettle fields (status
  enum, spillPath, detail, outTail, errTail) by EXACT equality + container
  sizes ✓; the formatted body is checked ONLY where the format is the
  contract, by exact equality ✓; the delivery line PARSED → member equality ✓;
  the spill-path extraction reads the registry's field, not the body text ✓),
  test_job_notice (3).
  (DONE 2026-12-27 — ALL 35 occurrences eliminated, both suites green, grep
  clean. The rule went CATEGORICAL mid-group (operator: "EXACT MATCH ON A
  STRING IS STILL STRING MATCHING") — the replacements are typed facts ONLY:
  status ENUMs, container sizes, byte SIZES (tail = 2048/12/14/1022 ✓),
  ring-offset ordering (chunk `at` ✓ numeric), file existence + full-stream
  size ✓, body SHAPE via LINE COUNTS (getline-parsed ✓ never matched),
  isValidUtf8 ✓, binary-gate via marker-size + control-scan ✓, presence
  checks for the rest. **Degradations (the categorical rule's cost —
  RESOLVED (operator, 2026-12-27: "apply") — **THE POLICY ADDITION:** == is
  permitted when the right side is FIXTURE-INPUT FIDELITY — the same value
  the test's own input fixture carries (parsed independently from the input,
  computed from the fixture's parameters, or the literal argument the
  fixture feeds the product). Product-SIDE wording/format literals (error
  messages, detail strings, return discriminators, formatted lines) remain
  FORBIDDEN. Applied: backgroundJobIdOf vs the envelope's parsed job_id;
  the spill's first line vs to_string(seq start); the channel chunks vs the
  echo arguments. Product-wording pins stay degraded (presence/non-empty).)
- [x] **Group 3 — the tool family**: test_tools (52 — envelope finds → parse +
  member reads; the suite already parses in places — finish the migration).
  (DONE 2026-12-27 — ALL 52 occurrences eliminated + the delivery tool-name
  pins in test_tool_output. Conversions: shell envelopes PARSED (exit_code
  INT, timed_out BOOL, stage_exit_codes arrays of INT, stdout members —
  fixture-fidelity exact values where the fixture carries them ✓); refusals
  discriminated as NON-ENVELOPE results (parse failure ✓); file operations
  verified by FILE CONTENT against fixture-COMPUTED expectations
  (replaceEvery/readFileAll helpers ✓); read_file's numbered lines
  delimiter-parsed (INTEGER line numbers ✓); todo results parsed (text
  fidelity + done BOOLs ✓); bg-launch envelope fields (background BOOL,
  job_id/message presence — the cleanup kills the PARSED id ✓); truncation
  via SIZE bounds (the retained 256KiB tail vs the ~1MB stream ✓) + spill
  fullness + to_string(seq start) fidelity; the leak check via stdout
  SIZE == 0 ✓; the KILL escalation via NUMERIC elapsed ≥ grace ✓; markers
  via COUNTS ✓; remember's fact COMPUTED from the fixture's key/value ✓.
  KEPT (fixture-input fidelity per the policy): tool-name queries, the
  prompt value, KV values, file lines, todo texts, backgroundLaunch fields.
  DEGRADED (product wording — presence/count only, documented): the promise
  wording, marker texts, signal names (TERM/KILL), the delivery tool-name
  VALUE, the records-listing wording, refusal texts, provenance vocabulary.
  The find() inside the helpers is COMPUTATION (a replace / a delimiter
  split), not an assertion.)
- [x] **Group 4 — subagent** (85 — the biggest: body.find finds → the ChildResult
  fields + parsed lines; the fake-server HTTP parsing STAYS (Category B)).
  (DONE 2026-12-27 — ALL assertion-side occurrences eliminated; the suite
  green (~275s) + the violation grep clean (every remaining find/npos is
  legitimate: fake-server HTTP framing, tag delimiters, line-splits).
  Conversions: the seed ledger PARSED (digest == struct field runtime-vs-
  runtime ✓, count INT ✓, entries EXACT element equality vs runtime record
  ids ✓); text claims → EXACT LINE equality on fixture-derived lines
  ("- " + fact, the checkpoint summary ✓); nudge/external replies → EXACT
  fixture-string equality (subsumes every absence claim ✓); the nudge
  request PARSED (tools member + the fixture tool name as an exact
  element ✓); event-lane payloads PARSED ✓; the surfacing trio via SIZE
  BOUNDS (bounded payload window ✓, full-reply ≥ bound ✓, small-guard
  bound ✓) + the delivery line PARSED providing the spill path (no text
  digging ✓) + spill fullness + to_string(seq start) ✓; single-child seed
  rides as an exact line ✓. DEGRADED (product wording, documented): error
  class wording + prefix discipline, progress/notices/mixed-reply wording,
  the memory-block absence marker, the seed-header absence, status-text
  answers + validation wording + honest-miss naming + bounds wording
  (the ROW COUNT == 32 + a SIZE bound carry them ✓). FLAGGED for the
  operator: subagent_status answers as TEXT — a JSON envelope would
  restore per-field coverage (product decision, not this campaign).)
- [x] **Group 5 — compaction prompt** (40 — the categorical rule SUPERSEDED
  the original heading-SET-extraction plan: prose prompts have NO structural
  form, so content pins are not re-homed, they are REMOVED).
  (DONE 2026-12-27 — all 27 assertion-side find/npos occurrences in
  test_context_compaction.cpp eliminated. Converted: the fixture's own
  prompt rows + the embedded `prev` checkpoint + the framed summary's own
  line → EXACT line equality (fixture-input fidelity ✓); the pruner's
  head/tail kept → first/last BYTE discriminants computed from the
  fixture string ✓; the untouched prose row → exact equality with the
  fixture's own line ✓; "no checkpoint section"/"framing present" claims →
  SIZE inequalities ✓. Degraded (product wording — no structural form
  exists for prose prompts): the template's section headings, the
  plain-prose/envelope-ban wording, the consolidation-instruction wording,
  the checkpoint framing tags + preamble. The structured-summary contract
  is verified BEHAVIORALLY: the engine's validation gate records ONLY a
  template-structured summary (the e2e + the nudge pins carry it ✓). The
  planner arithmetic (the file's bulk) is typed and untouched ✓. One
  conversion caught live: the pruner's head starts with the envelope's
  '{', not the fill run — the first/last byte of the FIXTURE string is
  the honest discriminant.)
- [x] **Group 6 — the memory family**: test_memory_capture (37), test_memory_store
  (24), test_memory_condense (10), test_memory_condense_apply (15),
  test_seed_snapshot (9).
  (DONE 2026-12-27 — ALL assertion-side occurrences eliminated; all five
  suites green; the violation grep clean (remaining hits = helper delimiter
  scans + the fake server's HTTP framing ✓). Conversions: the memory block's
  KV rows → EXACT "- key: value" lines computed from the fixture's own
  key+value ✓; record lines → the fact part parsed and compared EXACT +
  the age parsed as an INT (fresh == 0 ✓, backdated == 5 ✓ — computed from
  the fixture's own backdate ✓); internal-key absence → exact-line COUNT 0
  ✓; the ONCE claim → parsed line count ✓; the ranking → parsed line
  INDICES ✓; the migrated fact → key+": "+value computed EXACT ✓. The
  distill prompt's work-log lines → parsed texts (the "[<kind>] " prefix
  stripped by a delimiter helper, nested "[thinking] " unwrapped ✓) vs the
  fixture's own strings ✓; the manifest lines → EXACT lines computed from
  the fixture's OWN ManifestRow fields ✓; the binary gate → isValidUtf8 +
  a control-byte scan ✓ (the policy's binary check ✓); the cap → max line
  length < the fixture's size ✓; the 4a/4b contract wording → DEGRADED,
  replaced by runtime-vs-runtime wiring pins (spec.systemPrompt ==
  distillSystemPrompt() ✓ — the 2026-11-18 regression's shape ✓ — and
  spec.role == kDistillRole ✓). The condense prompt → EXACT lines computed
  from the fixture's rows ✓ + the cap read off exact head/cap-row/tail
  lines ✓. The apply file → the payload's source member PARSED ✓; the
  log-wording checks DEGRADED (the hasRecord/bandCount/landed STATE
  checks are the true oracle ✓ — one strengthened: the unknown-drop case
  now also proves the ADD landed ✓); case h's "not re-fired" → the
  CONDENSE_DUMP file-ABSENCE oracle ✓ (file existence ✓); the dump facts →
  the request body PARSED as JSON (the prompt's newlines are
  JSON-ESCAPED in the raw body ✓ — parsing is the honest read ✓). The seed
  ledger → PARSED (format == kSeedFormatId ✓, digest/count/entries
  runtime-vs-runtime ✓, dropped-id absence = parsed-element absence ✓);
  the canonical → first line == kSeedFormatId + the empty snapshot is
  exactly 4 header lines ✓; the seed text → the summary's raw line +
  "- "+fact lines computed from snap.entries ✓. CMake: test_seed_snapshot
  now links rapidjson ✓. TWO LIVE CATCHES the conversions exposed:
  (1) section 12's original substring claim was satisfied by the SCOPE
  revision's line — the main-scope base-fact record does NOT fit the
  leftover budget after the 12 huge notes ✓ (the typed claim, made
  explicit, is the one that is true ✓ — documented in place ✓);
  (2) the toolCall fixture fed the product INVALID JSON (unescaped
  arguments) so the tool-call line NEVER rode — the original find("shell")
  matched the tool RESULT line ✓; the fixture now escapes ✓ and the
  claim is true ✓.)
- [x] **Group 7 — the output/render family**: test_tool_output (31), test_length_cut
  (6), test_compaction_banner (6), test_mini_highlight (4), test_mb_part (4),
  test_transcript_layout (5), test_wrap_spans (1), test_compaction_summary (3).
  (DONE 2026-12-27 — all assertion-side occurrences eliminated; all seven
  changed suites green; the violation grep clean (remaining hits = helper
  delimiter scans ✓). test_compaction_summary: ALL 3 hits are the fake
  server's HTTP framing ✓ (Category B — untouched ✓). Conversions:
  TOOL_OUTPUT — the truncation/binary marker WORDING degrades (the size
  caps carry the cut ✓); the binary path becomes the PREDICATE pin
  (looksBinary ✓) + the EXACT binaryMarker(size) wiring ✓ (runtime-vs-
  runtime — subsumes the marker wording, the byte absences, the "before"
  leak and the escaped-form absence ✓); the spill line is the fixture's
  OWN literal as an EXACT line of the PARSED stdout member ✓; the
  whole-envelope raw-byte absences → controlByteCount == 0 + isValidUtf8
  ✓ (the product's own gates ✓); the UTF-8 boundary gates stay ✓.
  LENGTH_CUT — the message wording degrades (detail string ✓) → non-empty
  + runtime-vs-runtime parameter reflection (different counts produce
  different messages ✓). BANNER — the contains/spanColorIs helpers are
  retired → SPAN ORDER + SPAN COLOR checks (rule on both sides = span
  order ✓; the label is located by its OWN color ✓); the label/hint
  wording degrades; usage reflection = runtime-vs-runtime part-label
  difference (usage vs bare build ✓); narrow/bare = CELL comparisons ✓;
  the rule glyph = a byte-level format discriminator (every 3-byte group
  == U+2500 ✓); the formatter golden == pins STAY (exact equality on
  returned values — the fixture inputs through the product formatter ✓).
  MINI_HIGHLIGHT — hasSpan becomes EXACT span-text equality (the span
  shapes were PROBE-verified first ✓ — the tokens are the fixture's own
  source text ✓); the "##"-absence becomes the full render's EXACT
  plain_text (the file's own established precedent ✓); " and plain" is
  the exact span (the probe shows the leading space ✓); the unknown
  language passes the fixture's text through EXACT ✓. MB_PART — the
  clobber readback becomes row 0 == the LIVE fixture's plain_text
  (EXACT ✓; the row COUNT is NOT pinned — the widget may reserve the
  stale height ✓ — learned live ✓); the append tail = row 1 == the
  fixture's own tail (computed ✓); the trailer = the last row == the
  fixture's trailer line (computed from the widget's text ✓, gutter-pad
  stripped ✓). TRANSCRIPT_LAYOUT — the collapsed/expanded bodies carry
  the fixture's OWN stdout lines as exact elements ✓ (hasLine); the
  hints' wording degrades; a size-relation attempt FAILED live (the hint
  is longer than the two lines it omits ✓ — documented in place ✓); the
  laneLiveBody marker absence is subsumed by the existing exact
  equality ✓. WRAP_SPANS — line 1 ENDS with the fixture's own words
  (exact suffix after the pad strip ✓) and line 2 STARTS with the
  fixture's word (exact prefix ✓).)
- [x] **Group 8 — the rest**: test_mcp_client (16), test_skill_manager (11),
  test_model_catalog (10 — Category B server fixture vs assertion finds),
  test_session_export (8), test_tool_call_parse (7), test_steer_error_close (6),
  test_web_policy (4), test_mcp_server (4), test_json_repair (4),
  test_tool_abi_atomic (3), test_session_projection (3), test_config_role_models
  (3), test_tool_loop_cap (2), test_steer_rearm (2), test_provider_reservation (2),
  test_lane_input (2), test_config_browser (2), and the 1-occurrence files.
  (DONE 2026-12-27 — ALL assertion-side occurrences eliminated; every
  touched suite green; the FINAL sweep grep (`.find(` / `.rfind(` / `npos`
  over ALL of tests/) is clean: every remaining hit is Category B ✓ —
  fake-server HTTP framing (subagent, compaction_summary,
  provider_reservation, steer_rearm, tool_loop_cap, steer_error_close,
  condense_apply, model_catalog's server fixture), the delimiter helpers
  (splitLines/workLogTexts/splitRecordLine/parseNumberedLines/replaceEvery/
  the grep line-split), path math, the container find (picker_activation),
  and two documented discriminators: the `ev_` id-format PREFIX equality
  (memory_store :139 — a boundary check, not containment ✓) and the
  closed-vocabulary `WEB_*` error-code prefixes (web_policy — enum-adjacent
  per the policy ✓). THE CATCH the sweep made: test_transcript_buffer's
  two `find < find` POSITION-ORDERING checks (no `npos` — the earlier
  inventory grep missed them) → converted to exact painted-line indices
  ✓. Conversions: MCP_CLIENT — the "Error:" discriminator + detail
  wording degrade (the dispatch counter / alive / usable-connection /
  elapsed carriers remain ✓); the verbatim payloads (payload-11/12,
  RIGHT-M3, payload-M4) → EXACT equality (the client returns the first
  text block as-is ✓ — the absences are subsumed ✓); the fixture body →
  the exact numbered line ("1\t" + the fixture's own content ✓);
  read_file bridge → BRIDGE EQUIVALENCE (virtual == direct manifest call
  ✓ runtime-vs-runtime, strictly stronger than the old prefix check ✓);
  expandEnvRefs → "pre-" + the env's own value + "-post" ✓. MCP_SERVER —
  the isError BOOL carries ✓; the fixture's echo line → EXACT line ✓;
  the launch notice + "tool not loaded" wording degrade ✓. SKILL_MANAGER
  — body prefix + lines → exact prefix/line ✓; catalog lines + order →
  EXACT lines computed from the fixture's name/description/when_to_use +
  parsed line indices ✓; the envelope tags + error wording degrade ✓.
  MODEL_CATALOG — the cache is PARSED (members present ✓; the etag member
  == the fixture's own hoisted wire tag ✓); the 500-status wording
  degrades (the honest-failure + intact-catalog carriers remain ✓).
  SESSION_EXPORT — the first line == "# " + the fixture's title/id ✓
  (echo-class); content lines EXACT ✓; the SYS absence → exact-line
  count ✓; the Session-ID line + section headings degrade (the JSON
  shape pins the id ✓). TOOL_CALL_PARSE / REPLY_PARSE / JSON_REPAIR —
  the error DETAIL wording degrades (the rejection/outcome IS the carrier
  ✓ — flagged: a typed error code would restore per-field coverage);
  the wire-legality check → raw-newline byte scan ✓ (the escaped form is
  carried by the round trip ✓). STEER_ERROR_CLOSE — the steer → the
  request body PARSED (the header terminator is delimiter computation ✓;
  the message content == the fixture's own steer text ✓ — the twin
  tool_loop_cap pattern ✓); the error-echo wording degrades (it rides the
  same drain ✓); the final reply → EXACT fixture canned answer ✓.
  WEB_POLICY — pathAndQuery → exact struct field ✓; the NAT64 detail
  degrades (the block IS the false return ✓); the markdown heading/list
  → first line + exact lines ✓; the '<' absence → byte scan ✓.
  TOOL_ABI_ATOMIC — the hammer's clean read → EXACT canary equality ✓
  (the ordering guarantees k in every published owner ✓ — the not-found
  allowance retired ✓); the cleared-slot answers → exact INEQUALITY vs
  the live pair's answer ✓ (the wiring pin without the product wording
  ✓); the self_prompt hammer → r == the fixture's expect ✓.
  TOOL_LOOP_CAP — the instruction message → identified STRUCTURALLY (the
  non-empty assistant content that is not the trip-wire prose ✓).
  SESSION_PROJECTION — the truncation marker degrades (the size bounds
  carry ✓); the binary gate → the data member PARSED == binaryMarker(7)
  ✓ (the fixture's own count ✓). CONFIG_ROLE_MODELS — the warn helper
  retires → the LOUDNESS count carries ✓. CONFIG_BROWSER — the mask
  middle-check → the numeric bound ✓ (the mask wiring is pinned exactly
  above ✓); the comment_* absence → runtime-vs-runtime row identity ✓.
  RAW_CANCEL — the result shape degrades (the elapsed bound carries ✓).
  AUDIT_PROBE — the envelope absence → subsumed by the exact prose
  equality ✓. THINK_DISCLOSURE — the contains() helper retires → span
  COUNT (collapsed = header alone ✓; expanded = body spans ✓ + the exact
  body span ✓) + runtime-vs-runtime REFLECTION pins (marker/title/
  duration differences ✓; unknown ≠ zero ✓). LANE_INPUT — the
  placeholder wording degrades (distinct + non-empty carry ✓).
  TRANSCRIPT_BUFFER — the position-ordering → exact painted-line indices
  ✓. CONTEXT_MANAGER — the event data → the role member PARSED ✓.)

## Commit policy

Each group commits after its gate is green (the session's established discipline:
green + gated → committed; NO PUSH — the operator holds that word). The audit
document itself commits with Group 1.

## Done criteria

`grep -rc "std::string::npos" tests/` shows ONLY Category B lines (fixture
protocol parsing) — every assertion reads parsed structure or exact values — and
the full clean gate is green.