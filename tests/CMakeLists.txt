# Unit tests — dependency-light, EXCLUDE_FROM_ALL, registered via add_test.
# Pure-logic tests only, no network, no TUI.
# Build all with: cmake --build build --target tests

enable_testing()

add_executable(test_context_manager EXCLUDE_FROM_ALL test_context_manager.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_context_manager PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_context_manager PRIVATE SQLite::SQLite3)

add_test(NAME context_manager COMMAND test_context_manager)

# Convenience aggregate: cmake --build build --target tests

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
  ../src/core/llm_rate_limiter.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp)
# The plugin .so files must exist before the test executes.
add_dependencies(test_tools tool_shell tool_read_file tool_write_file
  tool_edit_file tool_glob tool_grep tool_web_search tool_web_fetch
  tool_todo tool_think tool_ask_user tool_remember tool_skill
  tool_job_output tool_job_list tool_job_kill tool_subagent
  tool_self_prompt)
target_include_directories(test_tools PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_tools PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_tools PRIVATE jsoncpp_lib SQLite::SQLite3 CURL::libcurl)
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
target_link_libraries(test_mcp_server PRIVATE jsoncpp_lib SQLite::SQLite3 CURL::libcurl)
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
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_mcp_client PRIVATE jsoncpp_lib SQLite::SQLite3 CURL::libcurl)
set_target_properties(test_mcp_client PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_mcp_client PRIVATE "-rdynamic")
if(HAVE_VALIJSON)
  target_compile_definitions(test_mcp_client PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME mcp_client COMMAND test_mcp_client)

# ---- Pure-logic ports from qt-irc-test (safe: header-only or small TU) --------

# Header-only parse gate for tool_calls entries.
add_executable(test_tool_call_parse EXCLUDE_FROM_ALL test_tool_call_parse.cpp)
target_include_directories(test_tool_call_parse PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_tool_call_parse PRIVATE jsoncpp_lib)
add_test(NAME tool_call_parse COMMAND test_tool_call_parse)

# Envelope-text contract (2026-10-19 turn-death plan): the typed-parse
# gate, the native-final prefix guard, and the history-hygiene
# extraction — header-only, pinned standalone.
add_executable(test_envelope_text EXCLUDE_FROM_ALL test_envelope_text.cpp)
target_include_directories(test_envelope_text PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_envelope_text PRIVATE jsoncpp_lib)
add_test(NAME envelope_text COMMAND test_envelope_text)

# The typed session log's projection (Phase 2): the surface -> the
# provider's messages (the system node first, the tool results folded).
add_executable(test_session_projection EXCLUDE_FROM_ALL test_session_projection.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_session_projection PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_projection PRIVATE jsoncpp_lib)
add_test(NAME session_projection COMMAND test_session_projection)

# The typed session log's fold (Phase 2): the log -> the model-visible
# surface; a replacement splices its range out, an invalid one is rejected.
# The background job's structured notices (2026-11-13): the launch
# envelope's job id (PARSED, never matched as text) + the settled row's
# line.
add_executable(test_job_notice EXCLUDE_FROM_ALL test_job_notice.cpp)
target_include_directories(test_job_notice PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_job_notice PRIVATE jsoncpp_lib)
add_test(NAME job_notice COMMAND test_job_notice)

# The tool output's bound for the MODEL (2026-11-14): the inline copy is
# capped; the log keeps the full output.
add_executable(test_tool_output EXCLUDE_FROM_ALL test_tool_output.cpp)
target_include_directories(test_tool_output PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tool_output PRIVATE jsoncpp_lib)
add_test(NAME tool_output COMMAND test_tool_output)

# The session export (2026-11-13): markdown for humans + JSON for
# machines; both read the FOLD (the surface the model saw).
add_executable(test_session_export EXCLUDE_FROM_ALL test_session_export.cpp
  ../src/core/session_export.cpp
  ../src/core/session_projection.cpp)
target_include_directories(test_session_export PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_export PRIVATE jsoncpp_lib)
add_test(NAME session_export COMMAND test_session_export)

# The session registry (2026-11-13): the title column, the rename, the
# listing without the legacy table, the erase cascade over the typed log.
add_executable(test_session_registry EXCLUDE_FROM_ALL test_session_registry.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_session_registry PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_session_registry PRIVATE jsoncpp_lib SQLite::SQLite3)
add_test(NAME session_registry COMMAND test_session_registry)

add_executable(test_session_fold EXCLUDE_FROM_ALL test_session_fold.cpp)
target_include_directories(test_session_fold PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME session_fold COMMAND test_session_fold)

# Transcript events (plan C resume replay): record/get round-trip, seq
# ordering, eraseSession cascade. Pure logic on the real ContextManager
# (temp-dir scratch DB — never the production db).
add_executable(test_transcript_events EXCLUDE_FROM_ALL test_transcript_events.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_transcript_events PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_transcript_events PRIVATE SQLite::SQLite3)
add_test(NAME transcript_events COMMAND test_transcript_events)

# Compactions store: append-only per-session checkpoints, latest read-back,
# isolation, erase cascade (the memory-system fixes plan, Task 1).
add_executable(test_compaction_store EXCLUDE_FROM_ALL test_compaction_store.cpp
  ../src/core/context_manager.cpp)
target_include_directories(test_compaction_store PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_compaction_store PRIVATE SQLite::SQLite3)
add_test(NAME compaction_store COMMAND test_compaction_store)

# Header-only compaction planner.
add_executable(test_context_compaction EXCLUDE_FROM_ALL test_context_compaction.cpp)
target_include_directories(test_context_compaction PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME context_compaction COMMAND test_context_compaction)


# MiniHighlight: pure-logic markdown/syntax/diff span renderer.
add_executable(test_mini_highlight EXCLUDE_FROM_ALL test_mini_highlight.cpp)
target_include_directories(test_mini_highlight PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_mini_highlight PRIVATE nexustui::nexustui)
add_test(NAME mini_highlight COMMAND test_mini_highlight)

# model catalog (cache/load/normalized-lookup; refresh itself is not
# exercised — it needs the network).
add_executable(test_model_catalog EXCLUDE_FROM_ALL test_model_catalog.cpp
  ../src/core/model_catalog.cpp)
target_include_directories(test_model_catalog PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_model_catalog PRIVATE jsoncpp_lib CURL::libcurl)
add_test(NAME model_catalog COMMAND test_model_catalog)

# Header-only token accounting (uncached input = prompt_tokens - cached_tokens).
add_executable(test_token_accounting EXCLUDE_FROM_ALL test_token_accounting.cpp)
target_include_directories(test_token_accounting PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_token_accounting PRIVATE jsoncpp_lib)
add_test(NAME token_accounting COMMAND test_token_accounting)

add_executable(test_api_key_rotator EXCLUDE_FROM_ALL test_api_key_rotator.cpp
  ../src/core/api_key_rotator.cpp)
target_include_directories(test_api_key_rotator PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_api_key_rotator PRIVATE jsoncpp_lib)
add_test(NAME api_key_rotator COMMAND test_api_key_rotator)

add_executable(test_build_request_body EXCLUDE_FROM_ALL test_build_request_body.cpp
  ../src/core/build_request_body.cpp)
target_include_directories(test_build_request_body PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_build_request_body PRIVATE jsoncpp_lib)
add_test(NAME build_request_body COMMAND test_build_request_body)

add_executable(test_http_retry EXCLUDE_FROM_ALL test_http_retry.cpp
  ../src/core/api_key_rotator.cpp
  ../src/core/http_retry.cpp)
target_include_directories(test_http_retry PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_http_retry PRIVATE jsoncpp_lib)
add_test(NAME http_retry COMMAND test_http_retry)

add_executable(test_sse_adapter EXCLUDE_FROM_ALL test_sse_adapter.cpp
  ../src/core/sse_adapter.cpp)
target_include_directories(test_sse_adapter PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
target_link_libraries(test_sse_adapter PRIVATE jsoncpp_lib)
add_test(NAME sse_adapter COMMAND test_sse_adapter)

# Upstream Paragraph contract pins (post-revendor): word-boundary wraps,
# span colors across multibyte boundaries, wide-char adjacency, the
# wrap-cache zero-work repaint, and content-exactness across wraps.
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

# ClickableParagraph: the transcript tool-result click-to-expand state
# machine (press/release tolerance, widget-local anchoring, wheel
# pass-through). Synthetic Mouse events only — no terminal.
add_executable(test_clickable_paragraph EXCLUDE_FROM_ALL test_clickable_paragraph.cpp)
target_include_directories(test_clickable_paragraph PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_clickable_paragraph PRIVATE nexustui::nexustui)
add_test(NAME clickable_paragraph COMMAND test_clickable_paragraph)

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
  ../src/core/llm_rate_limiter.cpp
  ../src/core/build_request_body.cpp
  ../src/core/sse_adapter.cpp
  ../src/core/model_catalog.cpp
  ../src/core/session_projection.cpp)
add_dependencies(test_subagent tool_shell tool_read_file tool_write_file
  tool_edit_file tool_glob tool_grep tool_web_search tool_web_fetch
  tool_todo tool_think tool_ask_user tool_remember tool_skill
  tool_job_output tool_job_list tool_job_kill tool_subagent tool_self_prompt)
# Plugins resolve host classes at call time — export test-binary symbols.
target_link_options(test_subagent PRIVATE "-rdynamic")
target_include_directories(test_subagent PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_subagent PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_subagent PRIVATE jsoncpp_lib SQLite::SQLite3 CURL::libcurl)
if(HAVE_VALIJSON)
  target_compile_definitions(test_subagent PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME subagent COMMAND test_subagent)

# Settle-notice routing (2026-11-11): a notice that lands during a live turn
# steers into it; an idle agent gets it as the next prompt. Header-only.
add_executable(test_settle_route EXCLUDE_FROM_ALL test_settle_route.cpp)
target_include_directories(test_settle_route PRIVATE ${CMAKE_SOURCE_DIR}/src/core)
add_test(NAME settle_route COMMAND test_settle_route)

add_custom_target(tests DEPENDS test_context_manager test_tools test_mcp_server test_mcp_client test_mini_highlight
  test_tool_call_parse test_envelope_text test_length_cut test_transcript_events
  test_compaction_store
  test_context_compaction test_api_key_rotator test_http_retry
  test_build_request_body test_sse_adapter test_token_accounting test_model_catalog
  test_wrap_spans test_input_multiline test_clickable_paragraph test_skill_manager test_web_policy
  test_job_registry test_subagent test_mb_part test_transcript_buffer
  test_lane_nav test_status_fit test_child_lane_text test_cpu_probe
  test_settle_route test_session_fold test_job_notice test_session_registry
  test_session_export test_tool_output
  test_session_projection)
