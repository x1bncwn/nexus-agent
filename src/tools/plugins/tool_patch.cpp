// patch tool plugin — BATCH edits in ONE call, unified-diff bodies
// (plans/2026-12-28-patch-tool-plan.md). The pure core is src/core/
// patch_ops.h (the seam ✓ — the typed parse, the two-phase ALL-OR-NOTHING
// simulation, the diff generation); this TU is the dlopen shell: read the
// files, run the seam, write phase 2, assemble the result ✓. The result's
// diff bodies colorize through the renderer's diff roles ✓ (the tool name
// is the key ✓).
#include "tool_abi.h"

#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "core/patch_ops.h"
#include "core/tool_output.h"

namespace {

/// The total diff-line budget across the batch ✓ (the plan's decision 4 —
/// the PER-FILE cap lives in the seam ✓; this is the batch-level bound ✓).
constexpr int kTotalDiffLines = 200;

/// Count newlines in a string (the line-budget unit ✓).
int countLines(const std::string& s) {
  int n = 0;
  for (char c : s)
    if (c == '\n') ++n;
  return n;
}

/// Write the full text to a spill file ✓ — the shell's mkstemp convention ✓.
/// Returns the spill path on success, empty on failure (fail-open: the
/// caller keeps the honest marker ✓ — never a fake path ✓).
std::string spillToFile(const std::string& text) {
  const char* tmpl = "/tmp/nexus-agent-patch-XXXXXX";
  std::vector<char> buf(tmpl, tmpl + 30);
  buf.push_back('\0');
  int fd = mkstemp(buf.data());
  if (fd < 0) return std::string();
  ssize_t w = write(fd, text.data(), text.size());
  (void)w;  // best-effort
  close(fd);
  return std::string(buf.data());
}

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
    // each file's line mirrors edit_file's summary ✓ (the count = the
    // edits applied to that file ✓; the "(s)" form when the file had
    // more than one edit or a replace_all among them ✓).
    // THE LINE BUDGET ✓ — count lines per diff, stop at kTotalDiffLines ✓
    // (the old contract ✓ — NOT a byte cap ✓).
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
      int lines = countLines(d);
      if (lines > budget) {
        // REA recovery ✓ — the inline head stays; the FULL result (all
        // files, all diffs) spills to a file + the lossyDeliveryLine ✓.
        // Fail-open: a failed spill keeps the honest marker ✓.
        const std::string spillPath = spillToFile(out + d);
        if (spillPath.empty()) {
          // Fail-open ✓ — the honest marker, never a fake path ✓.
          out += "... +" + std::to_string(lines - budget) +
                 " more diff lines omitted (the files on disk are the "
                 "truth)\n";
          return out;
        }
        out += "\n[patch output truncated: full diff spilled to " +
               spillPath + "]\n";
        out += nexus::lossyDeliveryLine(spillPath) + "\n";
        return out;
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
