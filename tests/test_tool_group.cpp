// The tool-group classification seam (plans/2026-12-28-tool-grouping-
// plan.md Task 1) — the pins: every tool name classifies per the ruling,
// the path extraction is the PARSED member (never a text match), and the
// compatibility matrix is exact. Pure logic: no TUI, no network.
#include "tui/tool_group.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

using nexus::ToolGroupKind;

/// The classification table ✓ (the ruling-1 mapping — one row per tool
/// name; the expected class is a VECTOR element compared by index ✓).
static void test_classification() {
  struct Row {
    const char* name;
    ToolGroupKind kind;
  };
  const std::vector<Row> rows = {
      // Exploration — opencode's explorationTools mapped to our names.
      {"read_file", ToolGroupKind::Exploration},
      {"glob", ToolGroupKind::Exploration},
      {"grep", ToolGroupKind::Exploration},
      {"web_fetch", ToolGroupKind::Exploration},
      {"web_search", ToolGroupKind::Exploration},
      // Mutations — same-path folding ✓ (the operator's "same file"
      // requirement ✓; the fold is ONE entry with ONE body ✓).
      {"edit_file", ToolGroupKind::Mutation},
      {"write_file", ToolGroupKind::Mutation},
      // None — never folds.
      {"shell", ToolGroupKind::None},
      {"todo", ToolGroupKind::None},
      {"think", ToolGroupKind::None},
      {"skill", ToolGroupKind::None},
      {"subagent", ToolGroupKind::None},
      {"subagent_status", ToolGroupKind::None},
      {"job_output", ToolGroupKind::None},
      {"job_list", ToolGroupKind::None},
      {"job_kill", ToolGroupKind::None},
      {"ask_user", ToolGroupKind::None},
      {"remember", ToolGroupKind::None},
      {"self_prompt", ToolGroupKind::None},
      // Unknown + empty → None ✓.
      {"", ToolGroupKind::None},
      {"Read_File", ToolGroupKind::None},  // case-sensitive ✓
      {"readfile", ToolGroupKind::None},
  };
  for (const auto& r : rows)
    CHECK(nexus::toolGroupKind(r.name) == r.kind);
}

/// The path extraction: the PARSED `path` member ✓ — never a text match.
static void test_path_extraction() {
  CHECK(nexus::toolGroupPath(R"({"path":"src/main.cpp"})") ==
        "src/main.cpp");
  // Missing member → empty ✓.
  CHECK(nexus::toolGroupPath(R"({"old_string":"a"})").empty());
  // Malformed → empty ✓.
  CHECK(nexus::toolGroupPath("{not json").empty());
  // Non-object root (the typed-parse contract ✓) → empty ✓.
  CHECK(nexus::toolGroupPath(R"([{"path":"x"}])").empty());
  CHECK(nexus::toolGroupPath(R"("plain")").empty());
  // Empty input → empty ✓.
  CHECK(nexus::toolGroupPath("").empty());
  // The edit_file shape ✓ (the path rides alongside the edit members).
  CHECK(nexus::toolGroupPath(
            R"({"path":"src/a.cpp","old_string":"x","new_string":"y"})") ==
        "src/a.cpp");
}

/// The compatibility matrix ✓ (the 2026-12-29 rulings, exact).
static void test_compatibility() {
  const auto E = ToolGroupKind::Exploration;
  const auto M = ToolGroupKind::Mutation;
  const auto N = ToolGroupKind::None;
  // Exploration × exploration → true, ANY paths (kind-based ✓ —
  // including empty ✓ and different ✓).
  CHECK(nexus::toolGroupCompatible(E, "a", E, "b"));
  CHECK(nexus::toolGroupCompatible(E, "a", E, "a"));
  CHECK(nexus::toolGroupCompatible(E, "", E, ""));
  // Mutation × mutation → same non-empty path ONLY.
  CHECK(nexus::toolGroupCompatible(M, "src/a.cpp", M, "src/a.cpp"));
  CHECK(!nexus::toolGroupCompatible(M, "src/a.cpp", M, "src/b.cpp"));
  CHECK(!nexus::toolGroupCompatible(M, "", M, ""));          // empty ✗
  CHECK(!nexus::toolGroupCompatible(M, "", M, "src/a.cpp")); // empty ✗
  CHECK(!nexus::toolGroupCompatible(M, "src/a.cpp", M, "")); // empty ✗
  // Cross-class ✗ (both directions ✓).
  CHECK(!nexus::toolGroupCompatible(E, "a", M, "a"));
  CHECK(!nexus::toolGroupCompatible(M, "a", E, "a"));
  // None never folds ✓ (defensive — the painters never ask).
  CHECK(!nexus::toolGroupCompatible(N, "", N, ""));
  CHECK(!nexus::toolGroupCompatible(N, "a", E, "a"));
  CHECK(!nexus::toolGroupCompatible(E, "a", N, "a"));
}

int main() {
  test_classification();
  test_path_extraction();
  test_compatibility();
  if (failures > 0) {
    std::printf("tool_group: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("tool_group: all passed\n");
  return 0;
}