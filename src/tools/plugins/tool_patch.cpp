// patch tool plugin — BATCH edits in ONE call, unified-diff bodies
// (plans/2026-12-28-patch-tool-plan.md). The pure core is src/core/
// patch_ops.h (the seam ✓ — the typed parse, the two-phase ALL-OR-NOTHING
// simulation, the diff generation); this TU is the dlopen shell: read the
// files, run the seam, write phase 2, assemble the result ✓. The result's
// diff bodies colorize through the renderer's diff roles ✓ (the tool name
// is the key ✓).
#include "tool_abi.h"

#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "core/patch_ops.h"

namespace {

/// The total diff-line budget across the batch ✓ (the plan's decision 4 —
/// the PER-FILE cap lives in the seam ✓; this is the batch-level bound ✓).
constexpr int kTotalDiffLines = 200;

class PatchTool {
public:
  std::string execute(const rapidjson::Value& args) {
    // PHASE 0: parse + read ✓ — the batch reads every referenced file
    // first ✓ (a missing file is an honest error before ANY write ✓).
    const nexus::patch_ops::ParseResult parsed =
        nexus::patch_ops::parsePatchEdits(args);
    if (!parsed.ok) return parsed.error;
    std::map<std::string, std::string> files;
    for (const auto& ed : parsed.edits) {
      if (files.count(ed.path)) continue;
      std::ifstream f(ed.path, std::ios::binary);
      if (!f.is_open()) return "Error: cannot open " + ed.path;
      files[ed.path] = std::string((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
    }
    // PHASE 1: simulate ✓ — ALL-OR-NOTHING ✓ (any failure rejects the
    // whole batch; NOTHING is written ✓).
    const nexus::patch_ops::ApplyResult applied =
        nexus::patch_ops::applyPatchEdits(files, parsed.edits);
    if (!applied.ok) return applied.error;
    // PHASE 2: write ✓.
    for (const auto& fr : applied.files) {
      std::ofstream w(fr.path, std::ios::binary | std::ios::trunc);
      if (!w.is_open())
        return "Error: cannot reopen " + fr.path + " for writing";
      w.write(fr.after.data(), static_cast<std::streamsize>(fr.after.size()));
      if (!w.good()) return "Error: write failed for " + fr.path;
    }
    // The result: the PER-FILE EDITED summaries + the diff bodies ✓ —
    // the patch tool IS the edit tool, batched ✓. THE OPERATOR'S RULING
    // (2026-12-29): opencode NEVER prints "Patched" — the batch summary
    // was an addition ✓ and is GONE ✓; each file's line mirrors
    // edit_file's summary ✓ (the count = the edits applied to that file
    // ✓; the "(s)" form when the file had more than one edit or a
    // replace_all among them ✓ — edit_file's shape ✓).
    std::string out;
    int budget = kTotalDiffLines;
    for (const auto& fr : applied.files) {
      int edits = 0;
      bool allMode = false;
      for (const auto& ed : parsed.edits)
        if (ed.path == fr.path) {
          ++edits;
          if (ed.replace_all) allMode = true;
        }
      out += "Edited " + fr.path + " (" + std::to_string(edits) + " " +
             ((edits > 1 || allMode) ? "occurrence(s) replaced)\n"
                                     : "occurrence replaced)\n");
      const std::string d =
          nexus::patch_ops::unifiedDiffFor(fr.path, fr.before, fr.after);
      if (d.empty()) continue;
      int lines = 0;
      for (const char c : d)
        if (c == '\n') ++lines;
      if (lines > budget) {
        // The honest truncation ✓ — the files on disk are the truth ✓.
        out += "... +" + std::to_string(lines - budget) +
               " more diff lines omitted (the files on disk are the truth)\n";
        break;
      }
      out += d;
      budget -= lines;
    }
    return out;
  }
};

}  // namespace

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return PatchTool().execute(args);
}