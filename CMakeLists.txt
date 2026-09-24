cmake_minimum_required(VERSION 3.16)
project(nexus-agent LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(jsoncpp REQUIRED)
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

add_executable(nexus-agent
  src/main.cpp
  src/core/api_key_rotator.cpp
  src/core/http_retry.cpp
  src/core/llm_rate_limiter.cpp
  src/core/build_request_body.cpp
  src/core/model_catalog.cpp
  src/core/context_manager.cpp
  src/core/tool_validator.cpp
  src/core/tool_manager.cpp
  src/core/sse_adapter.cpp
  src/core/llama_client.cpp
  src/core/skill_manager.cpp
  src/core/job_registry.cpp
  src/tools/builtin_tools.cpp
  src/tools/web_policy.cpp
  src/config.cpp
  src/agent.cpp
  src/tui/file_tree_sidebar.cpp
)
target_include_directories(nexus-agent PRIVATE src)
target_link_libraries(nexus-agent PRIVATE
  CURL::libcurl OpenSSL::SSL OpenSSL::Crypto
  jsoncpp_lib SQLite::SQLite3 nexustui::nexustui)
if(HAVE_VALIJSON)
  target_compile_definitions(nexus-agent PRIVATE HAVE_VALIJSON)
endif()

enable_testing()
add_subdirectory(tests)

