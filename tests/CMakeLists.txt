# Unit tests — dependency-light, EXCLUDE_FROM_ALL, registered via add_test.
# Pure-logic tests only, no network, no TUI.
# Build all with: cmake --build build --target tests

enable_testing()

# The tests keep their assertions in EVERY build type. CMake's own
# Release/RelWithDebInfo flags carry -DNDEBUG to EVERY target — the
# tests included — which silently voids the plain assert() mains (eight
# test files use assert() as their ONLY mechanism). The RUNTIME targets
# take their NDEBUG from NEXUS_RUNTIME_NDEBUG (the root CMakeLists.txt);
# here -UNDEBUG (added after CMake's -DNDEBUG) strips it back off every
# test target, so an explicit Release build still fails loudly on a
# broken assertion instead of reporting a false green.
add_compile_options(-UNDEBUG)

add_executable(test_context_manager EXCLUDE_FROM_ALL test_context_manager.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_context_manager PRIVATE ${CMAKE_SOURCE_DIR}/src)
# rapidjson ✓ — context_manager.cpp parses the typed event payloads ✓ (the
# checkpoint summary ✓ — the 2026-11-16 seed handoff ✓).
target_link_libraries(test_context_manager PRIVATE rapidjson SQLite::SQLite3
                               OpenSSL::Crypto)

add_test(NAME context_manager COMMAND test_context_manager)

# Convenience aggregate: cmake --build build --target tests

# The response-format gate — the manual-envelope transport's validator.
add_executable(test_response_schema EXCLUDE_FROM_ALL test_response_schema.cpp)
target_include_directories(test_response_schema PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_response_schema PRIVATE rapidjson)
if(HAVE_VALIJSON)
  target_compile_definitions(test_response_schema PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME response_schema COMMAND test_response_schema)

# The per-request stall clock — one silence budget, two readers.
add_executable(test_stall_clock EXCLUDE_FROM_ALL test_stall_clock.cpp)
target_include_directories(test_stall_clock PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME stall_clock COMMAND test_stall_clock)

# The SSE fold + the stream finalizer — shared by the sync and async paths.
add_executable(test_sse_state EXCLUDE_FROM_ALL test_sse_state.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/build_request_body.cpp)
target_include_directories(test_sse_state PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_sse_state PRIVATE rapidjson CURL::libcurl)
add_test(NAME sse_state COMMAND test_sse_state)

add_executable(test_tools EXCLUDE_FROM_ALL test_tools.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/session_projection.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp)
# The plugin .so files must exist before the test executes.
# `tool_subagent_status` is HERE because the manifest names it ✓ — the
# test loads the FULL manifest ✓, so a targeted build of this target must
# not run against a STALE tracked binary ✓ (the plugin's POST_BUILD copy
# into tools/lib/ is what keeps the tracked artifact in step ✓).
add_dependencies(test_tools tool_shell tool_read_file tool_write_file
  tool_edit_file tool_glob tool_grep tool_web_search tool_web_fetch
  tool_todo tool_think tool_ask_user tool_remember tool_skill
  tool_job_output tool_job_list tool_job_kill tool_subagent
  tool_subagent_status tool_self_prompt)
target_include_directories(test_tools PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_tools PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_tools PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                       OpenSSL::Crypto)
# The shell plugin resolves JobRegistry host symbols at call time under
# RTLD_LAZY — test_tools must export them (the bg-launch contract pin).
set_target_properties(test_tools PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_tools PRIVATE "-rdynamic")
if(HAVE_VALIJSON)
  target_compile_definitions(test_tools PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME tools COMMAND test_tools)

# ---- MCP serve-mode protocol (Stage 1 outbound, plans/2026-09-30-*) -----------
add_executable(test_mcp_server EXCLUDE_FROM_ALL test_mcp_server.cpp
  ../src/mcp/mcp_server.cpp
  ../src/config.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/skill_manager.cpp
  ../src/core/tool_validator.cpp)
add_dependencies(test_mcp_server tool_read_file tool_glob tool_grep
  tool_shell tool_think tool_todo)
target_include_directories(test_mcp_server PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_mcp_server PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_mcp_server PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl)
set_target_properties(test_mcp_server PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_mcp_server PRIVATE "-rdynamic")
if(HAVE_VALIJSON)
  target_compile_definitions(test_mcp_server PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME mcp_server COMMAND test_mcp_server)

# ---- MCP inbound client (Stage 2, plans/2026-10-01-*) ------------------------
add_executable(test_mcp_client EXCLUDE_FROM_ALL test_mcp_client.cpp
  ../src/mcp/mcp_client.cpp
  ../src/config.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/skill_manager.cpp
  ../src/core/tool_validator.cpp)
add_dependencies(test_mcp_client tool_read_file tool_glob tool_grep
  tool_shell tool_think tool_todo nexus-agent)  # app = the Stage-1 serve fixture
target_include_directories(test_mcp_client PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_mcp_client PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  # The serve fixture is the binary built alongside these tests (the app
  # target is a dependency), never a stale prebuilt in another build dir.
  NEXUS_TEST_AGENT_BIN="${CMAKE_BINARY_DIR}/nexus-agent")
target_link_libraries(test_mcp_client PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl)
set_target_properties(test_mcp_client PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_mcp_client PRIVATE "-rdynamic")
if(HAVE_VALIJSON)
  target_compile_definitions(test_mcp_client PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME mcp_client COMMAND test_mcp_client)

# ---- Pure-logic ports from qt-irc-test (safe: header-only or small TU) --------

# Header-only parse gate for tool_calls entries.
add_executable(test_tool_call_parse EXCLUDE_FROM_ALL test_tool_call_parse.cpp)
target_include_directories(test_tool_call_parse PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_tool_call_parse PRIVATE rapidjson)
add_test(NAME tool_call_parse COMMAND test_tool_call_parse)

# The tool_call_mode / send_tools provider knobs (Task 2 of the transport
# plan): compiles the REAL config loader against temp files. Schema-active
# (the test chdirs to the source root), no network, no DB.
add_executable(test_provider_knobs EXCLUDE_FROM_ALL test_provider_knobs.cpp
  ../src/config.cpp)
target_include_directories(test_provider_knobs PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_provider_knobs PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_provider_knobs PRIVATE rapidjson)
if(HAVE_VALIJSON)
  target_compile_definitions(test_provider_knobs PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME provider_knobs COMMAND test_provider_knobs)

# The one reply-classification decision (Task 4): native + schema carriers
# → finalReply / toolCalls / malformed. Pure, header-only.
add_executable(test_reply_parse EXCLUDE_FROM_ALL test_reply_parse.cpp)
target_include_directories(test_reply_parse PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_reply_parse PRIVATE rapidjson)
add_test(NAME reply_parse COMMAND test_reply_parse)

# THE one assistant-message shape (2026-12-04 one-transport-shape plan):
# both carriers (native + schema) parse into the same typed reply; the
# writer emits the native assistant message. Header-only, pinned standalone.
add_executable(test_assistant_reply EXCLUDE_FROM_ALL test_assistant_reply.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_assistant_reply PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_assistant_reply PRIVATE rapidjson)
add_test(NAME assistant_reply COMMAND test_assistant_reply)

# Envelope-text contract (2026-10-19 turn-death plan): the typed-parse
# gate, the native-final prefix guard, and the history-hygiene
# extraction — header-only, pinned standalone.
add_executable(test_envelope_text EXCLUDE_FROM_ALL test_envelope_text.cpp)
target_include_directories(test_envelope_text PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_envelope_text PRIVATE rapidjson)
add_test(NAME envelope_text COMMAND test_envelope_text)

# The LENGTH-CUT exhaustion contract (2026-10-19 plan A.3): a
# finish_reason=="length" cut past the continuation budget is surfaced
# honestly, never silently accepted. Header-only, pinned standalone.
# (The target was missing while the `tests` DEPENDS list still named it —
# a fresh configure failed with "missing and no known rule to make it";
# the main tree's stale build dir hid it.)
add_executable(test_length_cut EXCLUDE_FROM_ALL test_length_cut.cpp)
target_include_directories(test_length_cut PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME length_cut COMMAND test_length_cut)

# The REQUEST-SHAPE line (2026-11-19 — the single child path): the message
# count, the roles, and the seed's STRUCTURED identity. Plus the ONE history
# shape (2026-12-04): the live writers vs the replay path's projection.
# Pure logic — no DB, no network.
add_executable(test_request_shape EXCLUDE_FROM_ALL test_request_shape.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_request_shape PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_request_shape PRIVATE rapidjson)
add_test(NAME request_shape COMMAND test_request_shape)

# AUDIT PROBE (temporary): the 2026-12-11 audit's concrete defect checks.
add_executable(test_audit_probe EXCLUDE_FROM_ALL test_audit_probe.cpp)
target_include_directories(test_audit_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_audit_probe PRIVATE rapidjson)
add_test(NAME audit_probe COMMAND test_audit_probe)

# The control-byte repair seam for tool-call arguments (the 2026-11 backlog
# item): a multi-line argument value survives BOTH carriers (the RapidJSON
# migration regression — the old jsoncpp reader was lenient).
add_executable(test_json_repair EXCLUDE_FROM_ALL test_json_repair.cpp)
target_include_directories(test_json_repair PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_json_repair PRIVATE rapidjson)
add_test(NAME json_repair COMMAND test_json_repair)

# The typed session log's projection (Phase 2): the surface -> the
# provider's messages (the system node first, the tool results folded).
add_executable(test_session_projection EXCLUDE_FROM_ALL test_session_projection.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_session_projection PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_projection PRIVATE rapidjson)
add_test(NAME session_projection COMMAND test_session_projection)

# The typed session log's fold (Phase 2): the log -> the model-visible
# surface; a replacement splices its range out, an invalid one is rejected.
# The background job's structured notices (2026-11-13): the launch
# envelope's job id (PARSED, never matched as text) + the settled row's
# line.
add_executable(test_job_notice EXCLUDE_FROM_ALL test_job_notice.cpp)
target_include_directories(test_job_notice PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_job_notice PRIVATE rapidjson)
add_test(NAME job_notice COMMAND test_job_notice)

# The live reply row's text (2026-12-04, the transport unification): the
# native carrier's deltas ARE the prose; the schema carrier's deltas are the
# assistant-message JSON -> its `content` value. Pure logic.
add_executable(test_live_reply_text EXCLUDE_FROM_ALL test_live_reply_text.cpp)
target_include_directories(test_live_reply_text PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME live_reply_text COMMAND test_live_reply_text)

# The tool output's bound for the MODEL (2026-11-14): the inline copy is
# capped; the log keeps the full output.
add_executable(test_tool_output EXCLUDE_FROM_ALL test_tool_output.cpp)
target_include_directories(test_tool_output PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tool_output PRIVATE rapidjson)
add_test(NAME tool_output COMMAND test_tool_output)

# The session export (2026-11-13): markdown for humans + JSON for
# machines; both read the FOLD (the surface the model saw).
add_executable(test_session_export EXCLUDE_FROM_ALL test_session_export.cpp
  ../src/core/session_export.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_session_export PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_export PRIVATE rapidjson)
add_test(NAME session_export COMMAND test_session_export)

# The session registry (2026-11-13): the title column, the rename, the
# listing without the legacy table, the erase cascade over the typed log.
add_executable(test_session_registry EXCLUDE_FROM_ALL test_session_registry.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_session_registry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_registry PRIVATE rapidjson SQLite::SQLite3
                               OpenSSL::Crypto)
add_test(NAME session_registry COMMAND test_session_registry)

add_executable(test_session_fold EXCLUDE_FROM_ALL test_session_fold.cpp)
target_include_directories(test_session_fold PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME session_fold COMMAND test_session_fold)

# Transcript events (plan C resume replay): record/get round-trip, seq
# ordering, eraseSession cascade. Pure logic on the real ContextManager
# (temp-dir scratch DB — never the production db).
add_executable(test_transcript_events EXCLUDE_FROM_ALL test_transcript_events.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_transcript_events PRIVATE ${CMAKE_SOURCE_DIR}/src)
# rapidjson ✓ — context_manager.cpp parses the typed event payloads ✓.
target_link_libraries(test_transcript_events PRIVATE rapidjson SQLite::SQLite3
                                 OpenSSL::Crypto)
add_test(NAME transcript_events COMMAND test_transcript_events)

# Header-only compaction planner.
add_executable(test_context_compaction EXCLUDE_FROM_ALL test_context_compaction.cpp)
target_include_directories(test_context_compaction PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME context_compaction COMMAND test_context_compaction)


# MiniHighlight: pure-logic markdown/syntax/diff span renderer.
add_executable(test_mini_highlight EXCLUDE_FROM_ALL test_mini_highlight.cpp)
target_include_directories(test_mini_highlight PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_mini_highlight PRIVATE nexustui::nexustui)
add_test(NAME mini_highlight COMMAND test_mini_highlight)

# model catalog (cache/load/normalized-lookup; the refresh is exercised
# against a LOOPBACK HTTP peer — the peer serves a real gzip body and a 304,
# so the test needs zlib to build the gzip stream).
find_package(ZLIB REQUIRED)
add_executable(test_model_catalog EXCLUDE_FROM_ALL test_model_catalog.cpp
  ../src/core/model_catalog.cpp)
target_include_directories(test_model_catalog PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_model_catalog PRIVATE rapidjson CURL::libcurl ZLIB::ZLIB)
add_test(NAME model_catalog COMMAND test_model_catalog)

# Header-only token accounting (uncached input = prompt_tokens - cached_tokens).
add_executable(test_token_accounting EXCLUDE_FROM_ALL test_token_accounting.cpp)
target_include_directories(test_token_accounting PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_token_accounting PRIVATE rapidjson)
add_test(NAME token_accounting COMMAND test_token_accounting)

add_executable(test_api_key_rotator EXCLUDE_FROM_ALL test_api_key_rotator.cpp
  ../src/core/api_key_rotator.cpp)
target_include_directories(test_api_key_rotator PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_api_key_rotator PRIVATE rapidjson)
add_test(NAME api_key_rotator COMMAND test_api_key_rotator)

# THE PROVIDER RESERVATION, END TO END (2026-12-17): two clients over the
# SAME pool (the agent + a subagent child — each builds its own LlamaClient
# from the same config) must NOT land on the same provider. Drives the real
# async dispatch loop against two LOOPBACK fake servers that park their
# replies, so both requests are on the wire at once by construction.
add_executable(test_provider_reservation EXCLUDE_FROM_ALL test_provider_reservation.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_provider_reservation PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_provider_reservation PRIVATE DEBUG_MESSAGEQUEUE)
target_link_libraries(test_provider_reservation PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                                          OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_provider_reservation PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME provider_reservation COMMAND test_provider_reservation)

add_executable(test_build_request_body EXCLUDE_FROM_ALL test_build_request_body.cpp
  ../src/core/build_request_body.cpp)
target_include_directories(test_build_request_body PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_build_request_body PRIVATE rapidjson)
add_test(NAME build_request_body COMMAND test_build_request_body)

add_executable(test_http_retry EXCLUDE_FROM_ALL test_http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/http_retry.cpp)
target_include_directories(test_http_retry PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_http_retry PRIVATE rapidjson)
add_test(NAME http_retry COMMAND test_http_retry)

add_executable(test_sse_adapter EXCLUDE_FROM_ALL test_sse_adapter.cpp
  ../src/core/sse_adapter.cpp)
target_include_directories(test_sse_adapter PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_sse_adapter PRIVATE rapidjson)
add_test(NAME sse_adapter COMMAND test_sse_adapter)

# Upstream Paragraph contract pins (post-revendor): word-boundary wraps,
# span colors across multibyte boundaries, wide-char adjacency, the
# wrap-cache zero-work repaint, and content-exactness across wraps.
# The status bar's BACKGROUND: the default fill is the theme's panel_bg
# (upstream); the opt-in transparent bar paints on the TERMINAL's own
# background (the operator's 2026-11-22 ruling).
# The input line's MODE in the focused view: a child lane is READ-ONLY
# (we cannot prompt a subagent directly) and the parent's draft is
# stashed across the focus change. Pure — no terminal.
add_executable(test_lane_input EXCLUDE_FROM_ALL test_lane_input.cpp)
target_include_directories(test_lane_input PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lane_input COMMAND test_lane_input)

# The vendored Input's OPT-IN read-only composer + its multiline
# placeholder (the fork capabilities the read-only lane needs).
add_executable(test_input_readonly EXCLUDE_FROM_ALL test_input_readonly.cpp)
target_link_libraries(test_input_readonly PRIVATE nexustui::nexustui)
add_test(NAME input_readonly COMMAND test_input_readonly)

add_executable(test_status_bar EXCLUDE_FROM_ALL test_status_bar.cpp)
target_link_libraries(test_status_bar PRIVATE nexustui::nexustui)
add_test(NAME status_bar COMMAND test_status_bar)

add_executable(test_input_multiline EXCLUDE_FROM_ALL test_input_multiline.cpp)
target_link_libraries(test_input_multiline PRIVATE nexustui::nexustui)
add_test(NAME input_multiline COMMAND test_input_multiline)
# MessageBuffer redesign Task 1: the spans-as-source part model.
# MessageBuffer redesign Task 2: the part registry.
add_executable(test_transcript_buffer EXCLUDE_FROM_ALL test_transcript_buffer.cpp)
target_include_directories(test_transcript_buffer PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_transcript_buffer PRIVATE nexustui::nexustui)
add_test(NAME transcript_buffer COMMAND test_transcript_buffer)

add_executable(test_mb_part EXCLUDE_FROM_ALL test_mb_part.cpp)
target_include_directories(test_mb_part PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_mb_part PRIVATE nexustui::nexustui)
add_test(NAME mb_part COMMAND test_mb_part)

add_executable(test_wrap_spans EXCLUDE_FROM_ALL test_wrap_spans.cpp)
target_include_directories(test_wrap_spans PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_wrap_spans PRIVATE nexustui::nexustui)
add_test(NAME wrap_spans COMMAND test_wrap_spans)

add_executable(test_tool_group EXCLUDE_FROM_ALL test_tool_group.cpp)
target_include_directories(test_tool_group PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tool_group PRIVATE rapidjson)
add_test(NAME tool_group COMMAND test_tool_group)

add_executable(test_patch_ops EXCLUDE_FROM_ALL test_patch_ops.cpp)
target_include_directories(test_patch_ops PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_patch_ops PRIVATE rapidjson)
add_test(NAME patch_ops COMMAND test_patch_ops)

# Lane navigation (the 2026-10-26 subagent plan, Task 4): the pure cycle
# order + focus movement. Header-only, no TUI, no network.
add_executable(test_lane_nav EXCLUDE_FROM_ALL test_lane_nav.cpp)
target_include_directories(test_lane_nav PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lane_nav COMMAND test_lane_nav)

# The child lane's settled-body rule (the 2026-10-30 live lane battery):
# the decoded body wins over the raw streamed envelope. Header-only.
add_executable(test_child_lane_text EXCLUDE_FROM_ALL test_child_lane_text.cpp)
target_include_directories(test_child_lane_text PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME child_lane_text COMMAND test_child_lane_text)

# The render-path CPU probe (src/core/cpu_probe.hpp): the probe sits in the
# hot render path, so "off" must mean NO work at all (no clock read, no
# allocation, no record) and "on" must record per-name totals. ONE binary,
# TWO CTest entries — the env var decides the mode (the probe reads it once).
add_executable(test_cpu_probe EXCLUDE_FROM_ALL test_cpu_probe.cpp)
target_include_directories(test_cpu_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME cpu_probe_off COMMAND test_cpu_probe)
add_test(NAME cpu_probe_on COMMAND test_cpu_probe)
# The OFF entry must not inherit an enabling value from the environment.
set_tests_properties(cpu_probe_off PROPERTIES ENVIRONMENT "NEXUS_CPU_PROBE=")
set_tests_properties(cpu_probe_on PROPERTIES ENVIRONMENT "NEXUS_CPU_PROBE=1")

# Status-bar width fitting: the pure fit decision (title truncates first,
# the hint degrades last, the nav marker yields last of all).
add_executable(test_status_fit EXCLUDE_FROM_ALL test_status_fit.cpp)
target_include_directories(test_status_fit PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME status_fit COMMAND test_status_fit)

# The Ctrl+P palette's advertised text (the help must not lie about the
# key map: the plain arrows are the SESSION keys — the 2026-11-22 opencode
# ruling — and the Alt arrow family is GONE).
add_executable(test_help_text EXCLUDE_FROM_ALL test_help_text.cpp)
target_include_directories(test_help_text PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME help_text COMMAND test_help_text)

# ClickableParagraph: the transcript tool-result click-to-expand state
# machine (press/release tolerance, widget-local anchoring, wheel
# pass-through). Synthetic Mouse events only — no terminal.
add_executable(test_clickable_paragraph EXCLUDE_FROM_ALL test_clickable_paragraph.cpp)
target_include_directories(test_clickable_paragraph PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_clickable_paragraph PRIVATE nexustui::nexustui)
add_test(NAME clickable_paragraph COMMAND test_clickable_paragraph)

# The vendored TUI's Alt/meta decoding: ESC ESC [ A is exactly one
# Alt+Up (no stray Escape), the lone Escape still flushes, and the
# double-Esc interrupt survives. Synthetic bytes only — no terminal.
add_executable(test_vt_parser_alt EXCLUDE_FROM_ALL test_vt_parser_alt.cpp)
target_include_directories(test_vt_parser_alt PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_vt_parser_alt PRIVATE nexustui::nexustui)
add_test(NAME vt_parser_alt COMMAND test_vt_parser_alt)

# The vendored TUI's READER contract: a completed sequence owes no
# phantom Escape, the bracketed paste survives the grace flush, and the
# design's Escape semantics hold (ESC ESC x = Escape then Alt+x).
# Synthetic bytes only — no terminal.
add_executable(test_vt_parser_reader EXCLUDE_FROM_ALL test_vt_parser_reader.cpp)
target_include_directories(test_vt_parser_reader PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_vt_parser_reader PRIVATE nexustui::nexustui)
add_test(NAME vt_parser_reader COMMAND test_vt_parser_reader)

# The lane view's key map: the plain arrows are the SESSION keys (the
# 2026-11-22 opencode ruling — the Alt arrow family is GONE): the down
# arrow opens the subagent picker, left/right walk the sibling lanes, up
# returns to the parent. Pure table — no terminal.
add_executable(test_lane_keys EXCLUDE_FROM_ALL test_lane_keys.cpp)
target_include_directories(test_lane_keys PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lane_keys COMMAND test_lane_keys)

# The status bar's lane segment: the "viewing <lane>" marker and the
# "↓ N subagents" affordance (the affordance counts EVERY lane — the
# 2026-12-02 fix: it used to vanish when the children settled). Pure
# decision — no terminal.
add_executable(test_lane_status EXCLUDE_FROM_ALL test_lane_status.cpp)
target_include_directories(test_lane_status PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lane_status COMMAND test_lane_status)

# The picker's one-shot activation: the ghost Enter (the Enter that
# opened the picker) and the exactly-once action claim (nexustui
# dispatches the Enter twice). Pure state — no terminal.
#
# It also links the VENDORED FORK: the probe drives the real dispatch
# order (registered keys → the focused widget → the dialogs) against the
# real Button/focus classes, because the defect it pins (the ghost Enter
# picking the first row) only exists in that order.
add_executable(test_picker_activation EXCLUDE_FROM_ALL test_picker_activation.cpp)
target_include_directories(test_picker_activation PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_picker_activation PRIVATE nexustui::nexustui)
add_test(NAME picker_activation COMMAND test_picker_activation)

# The context gauge's text + percentage (the focused view's occupancy — the
# main's own numbers or the focused child lane's). Pure formatting — no
# terminal.
add_executable(test_child_usage EXCLUDE_FROM_ALL test_child_usage.cpp)
target_include_directories(test_child_usage PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME child_usage COMMAND test_child_usage)

# The transcript's viewport arithmetic: the pin target, the clamp, and the
# wheel (the wheel must move the ACTIVE view). Pure arithmetic — no
# terminal.
add_executable(test_viewport_geometry EXCLUDE_FROM_ALL test_viewport_geometry.cpp)
target_include_directories(test_viewport_geometry PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME viewport_geometry COMMAND test_viewport_geometry)

# The TAP CAPTURE (the transcript's mouse router): the widget that consumed
# the press is captured with its press-time geometry, so the release is
# routed to it even when the content moved under the finger.
add_executable(test_tap_capture EXCLUDE_FROM_ALL test_tap_capture.cpp)
target_include_directories(test_tap_capture PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tap_capture PRIVATE nexustui::nexustui)
add_test(NAME tap_capture COMMAND test_tap_capture)

# The ROW-TOP ANCHOR (a row that grows must open from its top): the
# geometry is PURE — the parts in paint order, the hidden ones counting
# nothing (the window read's rule). No terminal.
add_executable(test_row_anchor EXCLUDE_FROM_ALL test_row_anchor.cpp)
target_include_directories(test_row_anchor PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME row_anchor COMMAND test_row_anchor)

# The input line's PROMPT HISTORY (opencode's semantics): the draft
# guard, the draft slot, and the refusal that lets ↓ reach the picker.
add_executable(test_prompt_history EXCLUDE_FROM_ALL test_prompt_history.cpp)
target_include_directories(test_prompt_history PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME prompt_history COMMAND test_prompt_history)

# The picker's ONE-SHOT close hook (the 2026-11-23 picker segfault): the
# hook is taken out of the dialog BEFORE the close, so it survives the
# dialog's destruction. Pure — no terminal.
add_executable(test_picker_close EXCLUDE_FROM_ALL test_picker_close.cpp)
target_include_directories(test_picker_close PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME picker_close COMMAND test_picker_close)

# The parked thought block's disclosure: the header + body text and the
# reasoning title/body split. Pure text — no terminal.
add_executable(test_think_disclosure EXCLUDE_FROM_ALL test_think_disclosure.cpp)
target_include_directories(test_think_disclosure PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_think_disclosure PRIVATE nexustui::nexustui rapidjson)
add_test(NAME think_disclosure COMMAND test_think_disclosure)

# The compaction banner (opencode parity, the 2026-12-13 live audit): the
# hairline rule + the "Compaction · 183.3K in · 3.2K out" label and the
# usage-number shape. Pure text — no terminal.
add_executable(test_compaction_banner EXCLUDE_FROM_ALL test_compaction_banner.cpp)
target_include_directories(test_compaction_banner PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_compaction_banner PRIVATE nexustui::nexustui)
add_test(NAME compaction_banner COMMAND test_compaction_banner)

# Skill registry (qt-irc-test port): frontmatter parsing, normalization,
# autoload gating, catalog/body two-phase. Temp-dir scratch files only.
add_executable(test_skill_manager EXCLUDE_FROM_ALL test_skill_manager.cpp
  ../src/tools/skill_manager.cpp)
target_include_directories(test_skill_manager PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME skill_manager COMMAND test_skill_manager)

# Web policy (deepseek port): URL validation, SSRF/public-address gates
# with a STUBBED resolver (no network), NAT64 embed, redirect discipline,
# content-type/charset, HTML->text, search merge.
add_executable(test_web_policy EXCLUDE_FROM_ALL test_web_policy.cpp
  ../src/tools/web_policy.cpp)
target_include_directories(test_web_policy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_web_policy PRIVATE CURL::libcurl)
add_test(NAME web_policy COMMAND test_web_policy)

# Job registry (dsh packages/jobs port): ring/lossy reads, spill files,
# owner fence, kill + staged escalation, settle-notice suppression. Real
# child processes driven by hand-pumped pump() calls — no threads.
add_executable(test_job_registry EXCLUDE_FROM_ALL test_job_registry.cpp
  ../src/tools/job_registry.cpp)
target_include_directories(test_job_registry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_job_registry PRIVATE Threads::Threads)
add_test(NAME job_registry COMMAND test_job_registry)

# Subagent fork (dsh packages/subagent port): history boundary + seed
# copy, KV depth plumbing, child tool-registry composition. Pure logic.
add_executable(test_subagent EXCLUDE_FROM_ALL test_subagent.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
add_dependencies(test_subagent tool_shell tool_read_file tool_write_file
  tool_edit_file tool_glob tool_grep tool_web_search tool_web_fetch
  tool_todo tool_think tool_ask_user tool_remember tool_skill
  tool_job_output tool_job_list tool_job_kill tool_subagent
  tool_subagent_status tool_self_prompt)
# Plugins resolve host classes at call time — export test-binary symbols.
target_link_options(test_subagent PRIVATE "-rdynamic")
target_include_directories(test_subagent PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_subagent PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_subagent PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                            OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_subagent PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME subagent COMMAND test_subagent)

# Settle-notice routing (2026-11-11): a notice that lands during a live turn
# steers into it; an idle agent gets it as the next prompt. Header-only.
add_executable(test_settle_route EXCLUDE_FROM_ALL test_settle_route.cpp)
target_include_directories(test_settle_route PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME settle_route COMMAND test_settle_route)

# The context-window resolution (2026-11-15): the provider pool's floor →
# the explicit global → the catalog → 0. Header-only.
add_executable(test_context_window EXCLUDE_FROM_ALL test_context_window.cpp)
target_include_directories(test_context_window PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME context_window COMMAND test_context_window)

# The steer coalescing (2026-11-15, kimi parity): consecutive operator
# steers merge into ONE user message; a notice stays separate and breaks
# the run. Header-only.
add_executable(test_steer_coalesce EXCLUDE_FROM_ALL test_steer_coalesce.cpp)
target_include_directories(test_steer_coalesce PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME steer_coalesce COMMAND test_steer_coalesce)

# The steer-at-turn-close RE-ARM (2026-12-10): a steer that arrives while
# the FINAL request is in flight is drained at the close; the request must
# go back on the wire. Without the fix the agent parked until the wait's
# 1-hour safety net expired (the UI stuck busy, the operator's next prompt
# stuck in the queue). Drives the real async dispatch loop against a local
# fake server.
add_executable(test_steer_rearm EXCLUDE_FROM_ALL test_steer_rearm.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_steer_rearm PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_steer_rearm PRIVATE DEBUG_MESSAGEQUEUE)
target_link_libraries(test_steer_rearm PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                                          OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_steer_rearm PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME steer_rearm COMMAND test_steer_rearm)

# THE ERROR-CLOSE STEER DRAIN (2026-12-21): a steer queued while the turn's
# request was in flight must not be stranded by an ERROR close — the close
# drains + re-arms, exactly like the interrupt/clean-final/abort siblings.
# Drives the real async dispatch loop against a fake server that answers
# 504 three times (the gateway-timeout shape) and then the 200 answer;
# NEXUS_TEST_RETRY_ATTEMPTS=3 reaches the error close in ~2 s.
add_executable(test_steer_error_close EXCLUDE_FROM_ALL test_steer_error_close.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_steer_error_close PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_steer_error_close PRIVATE DEBUG_MESSAGEQUEUE)
target_link_libraries(test_steer_error_close PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                                          OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_steer_error_close PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME steer_error_close COMMAND test_steer_error_close)

# THE SET-MODEL LOCK CONTRACT (the 2026-12-15 audit, P1 #3): setModel must
# NOT hold mutex_ across the (blocking) catalog resolve — a resolver seam
# + snapshot/release/resolve/re-acquire with a model-changed re-check.
# The fake resolver is a condition-variable barrier (deterministic, no
# network): the pin's try_lock probe SUCCEEDS while the resolver is parked
# (RED before the fix — setModel held the lock for the resolver's whole
# duration), the window installs after release, and a stale resolution
# never clobbers a newer setModel.
add_executable(test_set_model_lock EXCLUDE_FROM_ALL test_set_model_lock.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_set_model_lock PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_set_model_lock PRIVATE rapidjson SQLite::SQLite3
  CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_set_model_lock PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME set_model_lock COMMAND test_set_model_lock)

# THE setModel POOL-SCOPE (the operator, 2026-12-24): the picker sets the CHAT
# model — only the general pool follows it; role-reserved providers keep their
# own model. Deterministic (a fake catalog resolver, no network).
add_executable(test_set_model_scope EXCLUDE_FROM_ALL test_set_model_scope.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_set_model_scope PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_set_model_scope PRIVATE rapidjson SQLite::SQLite3
  CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_set_model_scope PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME set_model_scope COMMAND test_set_model_scope)

# The tool-loop cap (2026-12-12): the graceful final step (opencode parity)
# — at the cap the tools are disabled for ONE more request and the model
# answers with a text-only summary, never an error row.
add_executable(test_tool_loop_cap EXCLUDE_FROM_ALL test_tool_loop_cap.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_tool_loop_cap PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_tool_loop_cap PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_tool_loop_cap PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                                          OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_tool_loop_cap PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME tool_loop_cap COMMAND test_tool_loop_cap)

# The compaction summary as a markdown ROW (2026-12-12, the B1 ruling): the
# summary reaches the UI through a dedicated sink (never as a plain Info
# line) and renders as markdown through the agent-reply renderer.
add_executable(test_compaction_summary EXCLUDE_FROM_ALL test_compaction_summary.cpp
  ../src/core/context_manager.cpp
  ../src/core/llama_client.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/subagent.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_compaction_summary PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_compaction_summary PRIVATE rapidjson SQLite::SQLite3 CURL::libcurl
                                          OpenSSL::Crypto nexustui::nexustui)
if(HAVE_VALIJSON)
  target_compile_definitions(test_compaction_summary PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME compaction_summary COMMAND test_compaction_summary)

# The per-target live state (2026-11-16): the park settles the TARGET's
# segment text (the review's C1 ✓). Header-only.
add_executable(test_paint_target EXCLUDE_FROM_ALL test_paint_target.cpp)
target_include_directories(test_paint_target PRIVATE ${CMAKE_SOURCE_DIR}/src
                           ${CMAKE_SOURCE_DIR}/third_party/nexus-tui)
# rapidjson ✓ — paint_target.h reaches transcript_layout.h (the row builders),
# which parses the reasoning payload.
target_link_libraries(test_paint_target PRIVATE rapidjson)
add_test(NAME paint_target COMMAND test_paint_target)

# The transcript's ROW SHAPES (2026-11-16, the parity plan's task 5): the
# pure pieces the row-producing painters share (the marquee, the result
# body, the thinking headers) — the main's and the lanes' are the SAME
# functions ✓. Header-only.
add_executable(test_transcript_layout EXCLUDE_FROM_ALL test_transcript_layout.cpp)
target_include_directories(test_transcript_layout PRIVATE ${CMAKE_SOURCE_DIR}/src
                           ${CMAKE_SOURCE_DIR}/third_party/nexus-tui)
target_link_libraries(test_transcript_layout PRIVATE rapidjson)
add_test(NAME transcript_layout COMMAND test_transcript_layout)

# The background job's OWNER resolution (2026-11-16): the settle event
# arrives on the parent's path but the row it flips lives in the LAUNCHING
# view's target (the main's or a child lane's). Header-only.
add_executable(test_job_owner EXCLUDE_FROM_ALL test_job_owner.cpp)
target_include_directories(test_job_owner PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME job_owner COMMAND test_job_owner)

# The LSH sketch (2026-11-16, the memory system's phase 4, task 1): the
# memory record's INDEX — the fixed-size weighted token-hash vector + the
# banded buckets (Ghidra's shape ✓). Header-only.
add_executable(test_memory_sketch EXCLUDE_FROM_ALL test_memory_sketch.cpp)
target_include_directories(test_memory_sketch PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME memory_sketch COMMAND test_memory_sketch)

# The memory RECORD STORE + the banded index (2026-11-16, phase 4, task 2):
# the merge-under-similarity path + the similarity selection under a token
# budget. SQLite (a temp DB ✓ — never the production one ✓).
add_executable(test_memory_store EXCLUDE_FROM_ALL test_memory_store.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_memory_store PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_memory_store PRIVATE rapidjson SQLite::SQLite3
                       OpenSSL::Crypto)
add_test(NAME memory_store COMMAND test_memory_store)

# The memory CAPTURE (2026-11-16, phase 4, task 3): the distiller's trigger
# + its watermark (the log IS the watermark) + its prompt + its two-layer
# output gate. Pure logic (header-only) — no DB, no network, no thread.
add_executable(test_memory_capture EXCLUDE_FROM_ALL test_memory_capture.cpp)
target_include_directories(test_memory_capture PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_memory_capture PRIVATE rapidjson)
add_test(NAME memory_capture COMMAND test_memory_capture)

# The deterministic EXTRACTOR (the deterministic memory distill, Task 1):
# structured mining of the tool/call arguments + the prose/reasoning signal
# passes — emits NOTHING on ambiguity. Header-only seam — the suite is pure.
add_executable(test_memory_extract EXCLUDE_FROM_ALL test_memory_extract.cpp)
target_include_directories(test_memory_extract PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_memory_extract PRIVATE rapidjson)
add_test(NAME memory_extract COMMAND test_memory_extract)

# The deterministic CONDENSE DECIDER (the deterministic memory distill,
# Task 2): delete-only merge + supersede over the local candidate view.
# Header-only seam — the suite is pure (no context_manager.h, no sqlite).
add_executable(test_memory_condense_decide EXCLUDE_FROM_ALL
  test_memory_condense_decide.cpp)
target_include_directories(test_memory_condense_decide PRIVATE
  ${CMAKE_SOURCE_DIR}/src)
add_test(NAME memory_condense_decide COMMAND test_memory_condense_decide)

# The MAIN-AGENT SEED (the deterministic memory distill, Task 3): the
# established-head set (query-independent), the marked section (empty store
# → OMITTED) and the child strip (byte-identical readback). SQLite (a temp
# DB ✓ — never the production one ✓).
add_executable(test_memory_seed_main EXCLUDE_FROM_ALL test_memory_seed_main.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_memory_seed_main PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_memory_seed_main PRIVATE rapidjson SQLite::SQLite3
                       OpenSSL::Crypto)
add_test(NAME memory_seed_main COMMAND test_memory_seed_main)

# The CONDENSE PASS (the deterministic memory distill, Task 4): the
# scheduled pass rides the deterministic decider — delete-only actions
# applied under the UNCHANGED guards (unknown-id drop, >50% whole-pass
# reject, backup veto). Real store (a temp DB ✓) + a default LlamaClient
# the condense path NEVER calls ✓ (the decider is local ✓). Engine-linked
# (the memory_condense_apply's recipe ✓); NO plugin deps ✓.
add_executable(test_memory_condense EXCLUDE_FROM_ALL
  test_memory_condense.cpp
  ../src/core/memory_capture.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_memory_condense PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_memory_condense PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_memory_condense PRIVATE rapidjson
                            SQLite::SQLite3 CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_memory_condense PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME memory_condense COMMAND test_memory_condense)

# The DISTILL APPLY: the end-to-end pin against a real store +
# a real LlamaClient riding the test-local fake endpoint (the
# test_subagent's shape ✓ — engine-linked; NO plugin deps ✓ — nothing dlopens).
add_executable(test_memory_condense_apply EXCLUDE_FROM_ALL
  test_memory_condense_apply.cpp
  ../src/core/memory_capture.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_memory_condense_apply PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_memory_condense_apply PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_memory_condense_apply PRIVATE rapidjson
                            SQLite::SQLite3 CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_memory_condense_apply PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME memory_condense_apply COMMAND test_memory_condense_apply)

# The distill CORRECTION RETRY: the two-attempt loop on the schema gate,
# against a real store + a real LlamaClient riding a sequenced fake endpoint
# (the condense_apply's shape ✓ — engine-linked; NO plugin deps ✓).
add_executable(test_memory_distill_retry EXCLUDE_FROM_ALL
  test_memory_distill_retry.cpp
  ../src/core/memory_capture.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_memory_distill_retry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_memory_distill_retry PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_memory_distill_retry PRIVATE rapidjson
                            SQLite::SQLite3 CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_memory_distill_retry PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME memory_distill_retry COMMAND test_memory_distill_retry)

# The repeat guard — the advisory chain's pure pins (canonicalization,
# exact-threshold firing, exclusion transparency, restart semantics, the
# preview bound). Header-only seam — the suite is pure ✓.
add_executable(test_repeat_guard EXCLUDE_FROM_ALL test_repeat_guard.cpp)
target_include_directories(test_repeat_guard PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_repeat_guard PRIVATE rapidjson)
add_test(NAME repeat_guard COMMAND test_repeat_guard)

# The raw-call cancel pin (G2 — Task 9): the stall-and-cancel guarantee the
# audit claimed was missing actually holds — this is its pin. Engine-linked
# (LlamaClient + deps); NO plugin deps ✓ — nothing dlopens.
add_executable(test_raw_cancel EXCLUDE_FROM_ALL test_raw_cancel.cpp
  ../src/core/context_manager.cpp
  ../src/tools/skill_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/core/tool_validator.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/subagent.cpp
  ../src/core/llama_client.cpp
  ../src/core/http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_raw_cancel PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_raw_cancel PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_raw_cancel PRIVATE rapidjson SQLite::SQLite3
                            CURL::libcurl OpenSSL::Crypto)
if(HAVE_VALIJSON)
  target_compile_definitions(test_raw_cancel PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME raw_cancel COMMAND test_raw_cancel)

# The SEED SNAPSHOT (2026-11-16, phase 4, task 4): the canonical,
# hash-committed fact set the subagent handoff carries (the spec §6 — REA's
# shape ✓). Pure logic (header-only) — no DB, no network.
add_executable(test_seed_snapshot EXCLUDE_FROM_ALL test_seed_snapshot.cpp)
target_include_directories(test_seed_snapshot PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_seed_snapshot PRIVATE rapidjson OpenSSL::Crypto)
add_test(NAME seed_snapshot COMMAND test_seed_snapshot)

# The ROLE-SPLIT provider pool (2026-11-18 — the live distiller fix): the
# general chat pool vs the role-reserved pools (the qt-irc-test port — the
# bot's clients.json provider blocks carry a `role` tag ✓). Pure logic
# (header-only) — no network, no curl.
add_executable(test_provider_pool EXCLUDE_FROM_ALL test_provider_pool.cpp)
target_include_directories(test_provider_pool PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME provider_pool COMMAND test_provider_pool)

# The CONFIG WRITER (the config-interface pass, Task 1): every UI-driven
# config.json write goes through ONE module — parse → patch the owned keys →
# atomic rename, transient .bak restored on failure. The pins walk the DOM
# (never string-match): key preservation against a file carrying live-shaped
# keys, the atomic-swap failure path, the remove-patch semantics.
add_executable(test_config_writer EXCLUDE_FROM_ALL test_config_writer.cpp
  ../src/core/config_writer.cpp)
target_include_directories(test_config_writer PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_config_writer PRIVATE rapidjson)
add_test(NAME config_writer COMMAND test_config_writer)

# The role_models pins (Task 2): the loader applies a role's default model to
# a reserved provider with no explicit model; the L3 + overlay-shadow warns
# are captured through the Logger test seam. config.cpp guards its valijson
# includes behind HAVE_VALIJSON (the main build has it — the schema check
# degrades to a skip when the schema file is not found from the test's cwd,
# which the role_models pins do not depend on).
add_executable(test_config_role_models EXCLUDE_FROM_ALL test_config_role_models.cpp
  ../src/config.cpp)
target_include_directories(test_config_role_models PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_config_role_models PRIVATE HAVE_VALIJSON)
target_link_libraries(test_config_role_models PRIVATE rapidjson)
add_test(NAME config_role_models COMMAND test_config_role_models)

# The schema-driven config-browser seam (the config-interface pass, Task 6):
# rows from the schema (a new knob appears automatically), the staged-edit
# store (stage/undo/serialize to the writer's ConfigPatch list), the secret
# masking rule, and the models surface (chat + per-role rows). Pure — no
# TUI, no terminal, no network; the REAL schema file pins the walker.
add_executable(test_config_browser EXCLUDE_FROM_ALL test_config_browser.cpp)
target_include_directories(test_config_browser PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_config_browser PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_config_browser PRIVATE rapidjson)
add_test(NAME config_browser COMMAND test_config_browser)

# The RATE-LIMITER's request-cost estimate is GONE (2026-11-19 — the single
# child path): the pre-flight estimate belonged to the legacy sync engine
# ✓ (its only caller ✓) — the async engine records the ACTUAL usage ✓
# (recordUsage ✓) and handles the 429s ✓, and a pre-flight sleep would stall
# the whole curl-multi dispatch loop ✓.

# The plugin-ABI atomic publish/acquire helpers (the use-after-free fix).
#
# The test is BEHAVIORAL: it dlopens the REAL plugin binaries and exercises
# the REAL race (the publisher swaps the injected owner while the worker
# calls the tool). It does NOT grep the sources (the operator's rule: no
# string matching in the tests).
add_executable(test_tool_abi_atomic EXCLUDE_FROM_ALL test_tool_abi_atomic.cpp
  ../src/tools/job_registry.cpp
  ../src/core/context_manager.cpp)
# The plugin .so files must exist before the test executes — the test
# dlopens them (a targeted build must not run against a STALE tracked
# binary).
add_dependencies(test_tool_abi_atomic tool_job_list tool_job_kill
  tool_job_output tool_shell tool_skill tool_remember tool_subagent
  tool_subagent_status tool_ask_user tool_self_prompt)
target_include_directories(test_tool_abi_atomic PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_tool_abi_atomic PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  NEXUS_PLUGIN_LIB_DIR="${CMAKE_SOURCE_DIR}/tools/lib")
target_link_libraries(test_tool_abi_atomic PRIVATE rapidjson SQLite::SQLite3
                      OpenSSL::Crypto ${CMAKE_DL_LIBS})
# The plugin resolves the JobRegistry host symbols at dlopen time (the
# plugin's undefined symbols come from the HOST executable) — the test
# must export them (the same contract as test_tools).
set_target_properties(test_tool_abi_atomic PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_tool_abi_atomic PRIVATE "-rdynamic")
add_test(NAME tool_abi_atomic COMMAND test_tool_abi_atomic)

add_custom_target(tests DEPENDS test_context_manager test_tools test_mcp_server test_mcp_client test_mini_highlight
  test_config_writer test_config_role_models test_config_browser
  test_tool_call_parse test_envelope_text test_length_cut test_transcript_events
  test_request_shape
  test_context_compaction test_api_key_rotator test_http_retry
  test_provider_reservation
  test_build_request_body test_sse_adapter test_token_accounting test_model_catalog
  test_wrap_spans test_input_multiline test_clickable_paragraph test_skill_manager test_web_policy test_tool_group test_patch_ops
  test_vt_parser_alt test_vt_parser_reader test_lane_keys test_child_usage test_viewport_geometry test_think_disclosure
  test_job_registry test_subagent test_mb_part test_transcript_buffer test_status_bar
  test_lane_input test_input_readonly test_picker_close test_tap_capture test_row_anchor
  test_prompt_history
  test_lane_nav test_status_fit test_child_lane_text test_cpu_probe test_help_text
  test_lane_status test_picker_activation
  test_settle_route test_session_fold test_job_notice test_session_registry
  test_session_export test_tool_output test_context_window
  test_steer_coalesce test_steer_rearm test_steer_error_close test_set_model_lock test_set_model_scope test_paint_target test_tool_loop_cap test_repeat_guard test_transcript_layout test_job_owner
  test_compaction_summary
  test_compaction_banner
  test_memory_sketch test_memory_store test_memory_capture test_memory_extract
  test_memory_condense_decide test_memory_seed_main test_memory_condense
  test_memory_condense_apply test_memory_distill_retry test_raw_cancel
  test_seed_snapshot test_provider_pool test_assistant_reply test_provider_knobs test_reply_parse
  test_session_projection test_live_reply_text test_tool_abi_atomic
  # The four extracted-core tests (the envelope/response-schema/SSE-state/
  # stall-clock headers) — registered with add_test above, so they MUST be
  # in this DEPENDS list too or a clean build leaves them unbuilt and ctest
  # reports them as "Not Run".
  test_response_schema test_sse_state test_stall_clock
  # The audit probe (the 2026-12-11 audit's concrete defect checks) —
  # registered with add_test above, so it MUST be in this DEPENDS list too
  # or a clean build leaves it unbuilt and ctest reports it as "Not Run"
  # (the 2026-12-11 gate: 74/75 with audit_probe "Not Run").
  test_audit_probe
  # The control-byte repair seam (the 2026-11 backlog item) — same rule ✓.
  test_json_repair)
