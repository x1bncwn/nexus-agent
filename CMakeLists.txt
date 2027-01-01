cmake_minimum_required(VERSION 3.16)
project(nexus-agent LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# --- Optimization default (2026-12-02) -----------------------------------
# The canonical build passes NO CMAKE_BUILD_TYPE, and CMake then compiles
# with no optimization flags at all. The live reasoning path measured ~2x
# the user CPU of an optimized build. When no build type is chosen, opt
# into the production flags; an explicit build type always wins.
#
# NDEBUG is applied to the RUNTIME targets only: the unit tests are plain
# assert() mains, so they must keep their assertions even when optimized.
set(NEXUS_DEFAULT_OPTIMIZED OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(NEXUS_DEFAULT_OPTIMIZED ON)
  # -fno-plt is DELIBERATELY NOT global: on a shared plugin it turns the
  # host-symbol calls into eager GLOB_DAT relocations, so dlopen resolves
  # e.g. ContextManager::getEvents at LOAD time even under RTLD_LAZY.
  # The plugin ABI allows a host to leave the actor-coupled setters unset
  # (the MCP test host does) — it must still be able to load the .so. The
  # executable gets -fno-plt below; plugins/tests do not.
  add_compile_options(-O3)
  add_link_options(-Wl,-O1)
endif()

set(NEXUS_RUNTIME_NDEBUG ${NEXUS_DEFAULT_OPTIMIZED})
if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
  set(NEXUS_RUNTIME_NDEBUG ON)
endif()

# Opt-in extras (portability stays the default):
#   NEXUS_NATIVE=ON  -> -march=native (host-CPU instructions; do not ship
#                       the resulting binary to a different machine)
#   NEXUS_LTO=ON     -> link-time optimization for the app
option(NEXUS_NATIVE "Build for the host CPU (-march=native)" OFF)
option(NEXUS_LTO "Enable link-time optimization for nexus-agent" OFF)
if(NEXUS_NATIVE)
  add_compile_options(-march=native)
endif()

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

# valijson is optional (JSON Schema validation of tool args / config).
find_package(valijson QUIET)
if(valijson_FOUND)
  set(HAVE_VALIJSON ON)
  message(STATUS "valijson found — schema validation enabled")
else()
  message(STATUS "valijson NOT found — building without schema validation")
endif()

# cpp-tui (single-header TUI) — VENDORED at third_party/nexus-tui/ since
# 2026-09-14 (upstream pinned commit 9543ee3c056583eea1fc44491c6c240f0df0b570,
# see third_party/nexus-tui/README for our local patches). Do NOT reintroduce
# FetchContent for this library; patches would be wiped on a clean build.
add_library(nexustui INTERFACE)
add_library(nexustui::nexustui ALIAS nexustui)
target_include_directories(nexustui INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nexus-tui)

# RapidJSON — VENDORED at third_party/rapidjson/ (upstream Tencent/rapidjson,
# pinned commit in its README). THE ONLY JSON LIBRARY: host, plugins, and
# tests must compile the SAME headers, because the plugin ABI crosses
# rapidjson::Value (DOM layout + default allocator must match). Header-only:
# the target carries the include dir and the std::string overload switch
# (upstream defaults RAPIDJSON_HAS_STDSTRING to 0).
add_library(rapidjson INTERFACE)
add_library(rapidjson::rapidjson ALIAS rapidjson)
target_include_directories(rapidjson INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rapidjson/include)
target_compile_definitions(rapidjson INTERFACE RAPIDJSON_HAS_STDSTRING=1)

# === Tool plugins (the ONLY tool path — qt-irc tool_manager port) ========
# One MODULE per tool, exporting tool_abi.h's `tool_execute`. Output goes to
# build/tools/lib; a POST_BUILD copy mirrors them into <repo>/tools/lib (the
# runtime search dir — TRACKED in git, like the 19 plugin binaries there; the
# repo-root run finds them without a build step).
# Plugin TUs bundle their own support code (web_policy for the web
# tools) — plugins never link app internals.
set(TOOLS_LIB_DIR ${CMAKE_BINARY_DIR}/tools/lib)
file(MAKE_DIRECTORY ${TOOLS_LIB_DIR})
set(PLUGIN_LIBS "")
function(nexus_tool_plugin name)
  add_library(tool_${name} MODULE ${ARGN})
  # tool_abi.h exports extern "C" tool_execute returning std::string —
  # deliberate (plugins and host link the same system libstdc++); the
  # clang return-type-c-linkage warning is noise across the 19 plugin
  # TUs, not an ABI defect. clang-only flag.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(tool_${name} PRIVATE -Wno-return-type-c-linkage)
  endif()
  set_target_properties(tool_${name} PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${TOOLS_LIB_DIR}
    PREFIX "lib" OUTPUT_NAME "tool_${name}")
  target_include_directories(tool_${name} PRIVATE src src/tools)
  # The plugin and the host MUST compile the SAME vendored rapidjson
  # (third_party/rapidjson) — the tool ABI crosses rapidjson::Value.
  target_link_libraries(tool_${name} PRIVATE rapidjson::rapidjson)
  if(HAVE_VALIJSON)
    target_compile_definitions(tool_${name} PRIVATE HAVE_VALIJSON)
  endif()
  if(NEXUS_RUNTIME_NDEBUG)
    target_compile_definitions(tool_${name} PRIVATE NDEBUG)
  endif()
  add_custom_command(TARGET tool_${name} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:tool_${name}> ${CMAKE_SOURCE_DIR}/tools/lib/)
  list(APPEND PLUGIN_LIBS tool_${name})
  set(PLUGIN_LIBS ${PLUGIN_LIBS} PARENT_SCOPE)
endfunction()

nexus_tool_plugin(shell    src/tools/plugins/tool_shell.cpp)
nexus_tool_plugin(read_file   src/tools/plugins/tool_read_file.cpp)
nexus_tool_plugin(write_file  src/tools/plugins/tool_write_file.cpp)
nexus_tool_plugin(edit_file   src/tools/plugins/tool_edit_file.cpp)
nexus_tool_plugin(patch   src/tools/plugins/tool_patch.cpp)
nexus_tool_plugin(glob     src/tools/plugins/tool_glob.cpp)
nexus_tool_plugin(grep     src/tools/plugins/tool_grep.cpp)
nexus_tool_plugin(web_search  src/tools/plugins/tool_web_search.cpp
                             src/tools/web_policy.cpp)
nexus_tool_plugin(web_fetch src/tools/plugins/tool_web_fetch.cpp
                             src/tools/web_policy.cpp)
nexus_tool_plugin(todo     src/tools/plugins/tool_todo.cpp)
nexus_tool_plugin(think    src/tools/plugins/tool_think.cpp)
nexus_tool_plugin(ask_user    src/tools/plugins/tool_ask_user.cpp)
nexus_tool_plugin(remember    src/tools/plugins/tool_remember.cpp)
nexus_tool_plugin(history     src/tools/plugins/tool_history.cpp)
nexus_tool_plugin(skill     src/tools/plugins/tool_skill.cpp)
nexus_tool_plugin(job_output src/tools/plugins/tool_job_output.cpp)
nexus_tool_plugin(job_list   src/tools/plugins/tool_job_list.cpp)
nexus_tool_plugin(job_kill   src/tools/plugins/tool_job_kill.cpp)
nexus_tool_plugin(subagent  src/tools/plugins/tool_subagent.cpp)
nexus_tool_plugin(subagent_status src/tools/plugins/tool_subagent_status.cpp)
nexus_tool_plugin(self_prompt src/tools/plugins/tool_self_prompt.cpp)

add_executable(nexus-agent
  src/main.cpp
  src/core/api_key_rotator.cpp
  src/core/config_writer.cpp  # the atomic-swap save (the /config UI's writer —
                              # Task 1 of the config-interface pass; the main
                              # binary links it from Task 7 on)
  src/core/http_retry.cpp
  src/core/build_request_body.cpp
  src/core/model_catalog.cpp
  src/core/context_manager.cpp
  src/core/memory_capture.cpp
  src/core/session_projection.cpp
  src/core/session_export.cpp
  src/core/tool_validator.cpp
  src/tools/tool_manager.cpp
  src/core/sse_adapter.cpp
  src/core/llama_client.cpp
  src/tools/skill_manager.cpp
  src/tools/job_registry.cpp
  src/tools/subagent.cpp
  src/config.cpp
  src/mcp/mcp_server.cpp
  src/mcp/mcp_client.cpp
  src/agent.cpp
)
target_include_directories(nexus-agent PRIVATE src)
if(NEXUS_DEFAULT_OPTIMIZED)
  # Executable-only: safe here (nothing dlopens symbols FROM the app's
  # call sites), and the plugin .so modules must keep lazy PLT binding.
  target_compile_options(nexus-agent PRIVATE -fno-plt)
endif()
if(NEXUS_RUNTIME_NDEBUG)
  target_compile_definitions(nexus-agent PRIVATE NDEBUG)
endif()
if(NEXUS_LTO)
  set_property(TARGET nexus-agent PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
# Plugins (dlopen'd .so modules) resolve host classes (JobRegistry,
# SkillManager, SubagentRunner, ContextManager) at CALL time — the host
# must export its symbols for RTLD_LAZY binding to find them
# (2026-09-28 live incident: shell(background:true) -> undefined symbol
# JobRegistry::startShellJob).
set_target_properties(nexus-agent PROPERTIES ENABLE_EXPORTS ON)
target_link_options(nexus-agent PRIVATE "-rdynamic")
target_link_libraries(nexus-agent PRIVATE
  CURL::libcurl OpenSSL::SSL OpenSSL::Crypto
  rapidjson::rapidjson SQLite::SQLite3 nexustui::nexustui)
if(HAVE_VALIJSON)
  target_compile_definitions(nexus-agent PRIVATE HAVE_VALIJSON)
endif()

enable_testing()
add_subdirectory(tests)

# The runtime needs the plugin .so set; tie them to the default build so a
# plain `cmake --build build` produces a runnable app.
add_custom_target(tool_plugins ALL DEPENDS ${PLUGIN_LIBS})

