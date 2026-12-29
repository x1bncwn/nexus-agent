#ifndef NEXUS_TOOL_GROUP_H
#define NEXUS_TOOL_GROUP_H

/** @file tool_group.h
 *  @brief The tool-group classification seam (the opencode-style
 *         transcript folding, plans/2026-12-28-tool-grouping-plan.md).
 *
 *  TWO GROUP CLASSES (the operator's rulings 2026-12-29):
 *   - Exploration = read_file, glob, grep, web_fetch, web_search —
 *     opencode's explorationTools set (routes/session/grouping/
 *     session.ts) mapped to our tool names. KIND-based: any two
 *     consecutive exploration calls fold. The group is ONE entry: the
 *     summary header; expanded, the BARE call lines (the opencode
 *     shape — "Explored: 1 read" → click → "Read path:range") and
 *     NOTHING else: a member's result body is NEVER drawn ✓.
 *   - Mutation = edit_file, write_file. PATH-based: consecutive calls
 *     fold only when the `path` argument is EQUAL and non-empty (the
 *     operator's "same file" requirement). The fold is ONE entry with
 *     ONE body: the header + a SINGLE accumulated result body (the
 *     member results joined ✓) — "two successive edits to one file
 *     fold into ONE tool call body, JUST LIKE OPENCODE" ✓. Joiners
 *     paint NO call line ✓.
 *   - Everything else is None — never folds.
 *
 *  The seam is PURE (the tool_output.h / transcript_layout.h pattern):
 *  classification, path extraction and the compatibility matrix — the
 *  paint wiring (main.cpp) consumes them; the unit tests pin them
 *  without a terminal.
 *
 *  THREAD SAFETY: pure functions over their arguments.
 */

#include <string>

#include "core/json_util.h"

namespace nexus {

/// The tool-group class of a tool call ✓.
enum class ToolGroupKind {
  None,        ///< never folds (shell, todo, think, skill, subagent, …)
  Exploration, ///< reads/searches — kind-based folding ✓
  Mutation,    ///< file mutations — same-path folding ✓ (ONE body ✓)
};

/// The class of a tool name ✓ (exact names; an unknown or empty name is
/// None ✓).
inline ToolGroupKind toolGroupKind(const std::string& toolName) {
  if (toolName == "read_file" || toolName == "glob" || toolName == "grep" ||
      toolName == "web_fetch" || toolName == "web_search")
    return ToolGroupKind::Exploration;
  if (toolName == "edit_file" || toolName == "write_file")
    return ToolGroupKind::Mutation;
  return ToolGroupKind::None;
}

/// The path argument of a tool call's arguments JSON ✓ — the parsed
/// `path` member; EMPTY on missing/malformed/non-object (an empty path
/// never groups a mutation ✓). The engine's `toolArg` IS the arguments
/// JSON string (toolArgMarquee already parses `path` from it ✓).
inline std::string toolGroupPath(const std::string& toolArgJson) {
  rapidjson::Document doc;
  if (!parseJsonObject(toolArgJson, doc)) return std::string();
  return getString(doc, "path");
}

/// Whether a NEW call folds into the OPEN group ✓ (the 2026-12-29
/// rulings, exact):
///   - exploration × exploration → true (any paths, including empty ✓ —
///     kind-based ✓);
///   - mutation × mutation → true only when BOTH paths are non-empty and
///     EQUAL ✓ (same file ✓);
///   - any cross-class pair, or either side None → false ✓.
inline bool toolGroupCompatible(ToolGroupKind openKind,
                                const std::string& openPath,
                                ToolGroupKind newKind,
                                const std::string& newPath) {
  if (openKind != newKind) return false;
  if (openKind == ToolGroupKind::Exploration) return true;
  if (openKind == ToolGroupKind::Mutation)
    return !openPath.empty() && openPath == newPath;
  return false;  // None × None (defensive — the painters never ask)
}

}  // namespace nexus

#endif  // NEXUS_TOOL_GROUP_H