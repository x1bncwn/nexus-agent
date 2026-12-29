#ifndef NEXUS_PATCH_OPS_H
#define NEXUS_PATCH_OPS_H

/** @file patch_ops.h
 *  @brief The patch tool's PURE seam (plans/2026-12-28-patch-tool-plan.md).
 *
 *  THREE pieces, all pure (the repo's seam pattern ✓ — unit-testable
 *  without dlopen, tests/test_patch_ops.cpp):
 *
 *  1. parsePatchEdits — the typed parse of the tool's args
 *     `{edits: [{path, old_string, new_string, replace_all?}]}` ✓. Every
 *     rejection names the edit index + the reason ✓; the errors carry the
 *     "Error: " convention (the MCP isError derivation reads it ✓).
 *
 *  2. applyPatchEdits — the TWO-PHASE ALL-OR-NOTHING simulation: every
 *     edit applies to the EVOLVING content (edit N sees edits 1..N-1 ✓ —
 *     exact match, unique unless replace_all — edit_file's own rules ✓).
 *     ANY failure rejects the WHOLE batch with an honest error and leaves
 *     the caller's files UNTOUCHED (a half-applied batch is worse than
 *     none ✓ — the parseCondenseActions philosophy ✓). The seam NEVER
 *     touches disk ✓ — the caller writes phase 2 from the results ✓.
 *
 *  3. unifiedDiffFor — the per-file unified diff (the operator's "DIFF
 *     HEADERS": `---`/`+++` + `@@` hunks + context ✓): common prefix/
 *     suffix line-trim, then an LCS over the mid region (bounded by
 *     kPatchDiffMaxMidCells ✓); a mid too large for the LCS (distant
 *     edits in a huge file) falls back to ONE naive hunk (bounded +
 *     honest ✓). The diff is DISPLAY text — the simulation is the truth
 *     ✓; the final line's newline state is not represented ✓. Per-file
 *     cap kPatchDiffMaxFileLines with an honest truncation note ✓.
 *
 *  THREAD SAFETY: pure functions over their arguments ✓.
 */

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "core/json_util.h"

namespace nexus {
namespace patch_ops {

/// The diff's bounds ✓ (the plan's decision 4).
inline constexpr int kPatchDiffContext = 3;  ///< context lines per hunk ✓
inline constexpr int kPatchDiffMaxFileLines = 60;  ///< the per-file cap ✓
/// The LCS cell cap ✓ — above it the naive single-hunk fallback rides ✓.
inline constexpr std::size_t kPatchDiffMaxMidCells = 1000000;

// ---------------------------------------------------------------------------
// 1. THE PARSE
// ---------------------------------------------------------------------------

/// One edit ✓ — the tool's edits[] item shape.
struct PatchEdit {
  std::string path;         ///< the file ✓
  std::string old_string;   ///< exact text to find ✓ (non-empty ✓)
  std::string new_string;   ///< the replacement ✓
  bool replace_all = false; ///< replace every occurrence ✓
};

/// The parse result ✓ — ok + the edits, or the honest error.
struct ParseResult {
  bool ok = false;
  std::string error;
  std::vector<PatchEdit> edits;
};

/// Parse the tool's arguments ✓ — `{edits: [...]}`. Typed member reads
/// (the parse policy ✓); the first bad item wins, named by index ✓.
inline ParseResult parsePatchEdits(const rapidjson::Value& args) {
  ParseResult r;
  if (!args.IsObject() || !args.HasMember("edits") ||
      !args["edits"].IsArray()) {
    r.error = "Error: `edits` array required — "
              "{edits:[{path, old_string, new_string, replace_all?}]}";
    return r;
  }
  const rapidjson::Value& arr = args["edits"];
  if (arr.Size() == 0) {
    r.error = "Error: `edits` must not be empty";
    return r;
  }
  for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
    const rapidjson::Value& e = arr[i];
    if (!e.IsObject()) {
      r.error = "Error: edits[" + std::to_string(i) + "] must be an object";
      return r;
    }
    for (const char* k : {"path", "old_string", "new_string"}) {
      if (!e.HasMember(k) || !e[k].IsString()) {
        r.error = "Error: edits[" + std::to_string(i) + "].`" + k +
                  "` must be a string";
        return r;
      }
    }
    if (e.HasMember("replace_all") && !e["replace_all"].IsBool()) {
      r.error = "Error: edits[" + std::to_string(i) +
                "].replace_all must be a boolean";
      return r;
    }
    PatchEdit ed;
    ed.path = getString(e, "path");
    ed.old_string = getString(e, "old_string");
    ed.new_string = getString(e, "new_string");
    if (e.HasMember("replace_all")) ed.replace_all = e["replace_all"].GetBool();
    if (ed.path.empty()) {
      r.error = "Error: edits[" + std::to_string(i) + "].path must not be empty";
      return r;
    }
    if (ed.old_string.empty()) {
      r.error = "Error: edits[" + std::to_string(i) +
                "].old_string must not be empty";
      return r;
    }
    r.edits.push_back(ed);
  }
  r.ok = true;
  return r;
}

// ---------------------------------------------------------------------------
// 2. THE SIMULATION (all-or-nothing)
// ---------------------------------------------------------------------------

/// One touched file's simulation result ✓ (the caller writes `after`).
struct FileResult {
  std::string path;
  std::string before;
  std::string after;
};

/// The apply result ✓ — ok + the touched files (FIRST-TOUCH order ✓), or
/// the honest error (which edit, which path, why ✓).
struct ApplyResult {
  bool ok = false;
  std::string error;
  std::vector<FileResult> files;
};

/// Apply the edits ✓ — the two-phase simulation (decision 3). Phase 1
/// runs entirely in memory over a COPY ✓; the caller's `files` map is
/// NEVER mutated ✓ (on failure the batch simply reports; on success the
/// caller promotes `r.files` to disk ✓).
inline ApplyResult applyPatchEdits(
    const std::map<std::string, std::string>& files,
    const std::vector<PatchEdit>& edits) {
  ApplyResult r;
  // Phase 1: simulate on a copy ✓.
  std::map<std::string, std::string> sim = files;
  std::vector<std::string> touched;  // first-touch order ✓
  for (std::size_t i = 0; i < edits.size(); ++i) {
    const PatchEdit& ed = edits[i];
    auto it = sim.find(ed.path);
    if (it == sim.end()) {
      r.error = "Error: edits[" + std::to_string(i) + "]: cannot open " +
                ed.path + " (the batch reads the files first)";
      return r;
    }
    std::string& content = it->second;
    // edit_file's own match rules ✓ — exact, unique unless replace_all.
    std::size_t pos = 0;
    int hits = 0;
    std::size_t first = std::string::npos;
    while ((pos = content.find(ed.old_string, pos)) != std::string::npos) {
      if (hits == 0) first = pos;
      ++hits;
      pos += ed.old_string.size();
    }
    if (hits == 0) {
      r.error = "Error: edits[" + std::to_string(i) +
                "]: old_string not found in " + ed.path +
                " (must match exactly, including whitespace)";
      return r;
    }
    if (hits > 1 && !ed.replace_all) {
      r.error = "Error: edits[" + std::to_string(i) + "]: old_string matched " +
                std::to_string(hits) + " times in " + ed.path +
                "; provide more surrounding context or set replace_all=true";
      return r;
    }
    std::string out;
    if (ed.replace_all) {
      out.reserve(content.size());
      pos = 0;
      std::size_t next;
      while ((next = content.find(ed.old_string, pos)) != std::string::npos) {
        out.append(content, pos, next - pos);
        out.append(ed.new_string);
        pos = next + ed.old_string.size();
      }
      out.append(content, pos, std::string::npos);
    } else {
      out = content;
      out.replace(first, ed.old_string.size(), ed.new_string);
    }
    content.swap(out);
    bool seen = false;
    for (const auto& t : touched)
      if (t == ed.path) {
        seen = true;
        break;
      }
    if (!seen) touched.push_back(ed.path);
  }
  // Phase 1 clean ✓ — build the results ✓ (the caller's map untouched ✓).
  for (const auto& p : touched) {
    FileResult fr;
    fr.path = p;
    fr.before = files.at(p);
    fr.after = sim.at(p);
    r.files.push_back(std::move(fr));
  }
  r.ok = true;
  return r;
}

// ---------------------------------------------------------------------------
// 3. THE DIFF
// ---------------------------------------------------------------------------

namespace detail {

/// The lines of a text (the trailing terminator is NOT an element ✓).
inline std::vector<std::string> diffSplit(const std::string& s) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= s.size()) {
    const std::size_t nl = s.find('\n', pos);
    if (nl == std::string::npos) {
      if (pos < s.size()) out.push_back(s.substr(pos));
      break;
    }
    out.push_back(s.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// One output line ✓ — ' ' context, '-' removed, '+' added.
struct DiffLine {
  char op;
  std::string text;
};

/// One hunk ✓ — the @@ numbers (1-based, inclusive counts ✓) + the lines.
struct Hunk {
  int oldStart = 1;
  int oldCount = 0;
  int newStart = 1;
  int newCount = 0;
  std::vector<DiffLine> lines;
};

/// The LCS op sequence over the mid regions ✓ (0=eq, 1=del-old, 2=ins-new).
inline std::vector<char> lcsOps(const std::vector<std::string>& oldM,
                                const std::vector<std::string>& newM) {
  const std::size_t W = newM.size() + 1;
  std::vector<int> dp((oldM.size() + 1) * W, 0);
  for (std::size_t i = 1; i <= oldM.size(); ++i)
    for (std::size_t j = 1; j <= newM.size(); ++j)
      dp[i * W + j] =
          (oldM[i - 1] == newM[j - 1])
              ? dp[(i - 1) * W + (j - 1)] + 1
              : std::max(dp[(i - 1) * W + j], dp[i * W + (j - 1)]);
  std::vector<char> ops;
  std::size_t i = oldM.size(), j = newM.size();
  while (i > 0 && j > 0) {
    if (oldM[i - 1] == newM[j - 1]) {
      ops.push_back(0);
      --i;
      --j;
    } else if (dp[(i - 1) * W + j] >= dp[i * W + (j - 1)]) {
      ops.push_back(1);
      --i;
    } else {
      ops.push_back(2);
      --j;
    }
  }
  while (i > 0) {
    ops.push_back(1);
    --i;
  }
  while (j > 0) {
    ops.push_back(2);
    --j;
  }
  std::reverse(ops.begin(), ops.end());
  // THE READING ORDER ✓ — within each change group, the DELETIONS come
  // before the INSERTIONS (the unified-diff convention ✓; the backtrack's
  // tie order is arbitrary ✓). The normalization is stable within each
  // kind ✓ and preserves the group's op multiset ✓.
  for (std::size_t k = 0; k < ops.size();) {
    if (ops[k] == 0) {
      ++k;
      continue;
    }
    const std::size_t start = k;
    while (k < ops.size() && ops[k] != 0) ++k;
    std::vector<char> grp(ops.begin() + start, ops.begin() + k);
    ops.erase(ops.begin() + start, ops.begin() + k);
    std::size_t ins = start;
    for (const char c : grp)
      if (c == 1) ops.insert(ops.begin() + ins++, c);
    for (const char c : grp)
      if (c == 2) ops.insert(ops.begin() + ins++, c);
  }
  return ops;
}

/// Build the hunks from the FULL op sequence ✓ — context
/// kPatchDiffContext around every change; changes separated by ≤ 2×
/// context eq lines MERGE into one hunk (the standard discipline ✓).
inline std::vector<Hunk> buildHunks(const std::vector<char>& ops,
                                    const std::vector<std::string>& oldL,
                                    const std::vector<std::string>& newL) {
  // The change groups: maximal runs of non-eq ops.
  struct Change {
    std::size_t from, to;  // [from, to)
  };
  std::vector<Change> changes;
  for (std::size_t k = 0; k < ops.size();) {
    if (ops[k] == 0) {
      ++k;
      continue;
    }
    const std::size_t start = k;
    while (k < ops.size() && ops[k] != 0) ++k;
    changes.push_back({start, k});
  }
  // The per-op line positions ✓ (old consumes eq+del; new consumes eq+ins).
  std::vector<int> oldAt(ops.size(), 0), newAt(ops.size(), 0);
  int o = 0, n = 0;
  for (std::size_t k = 0; k < ops.size(); ++k) {
    oldAt[k] = o;
    newAt[k] = n;
    if (ops[k] != 2) ++o;
    if (ops[k] != 1) ++n;
  }
  std::vector<Hunk> hunks;
  std::size_t ci = 0;
  while (ci < changes.size()) {
    // Merge the following changes while the eq gap ≤ 2×context ✓.
    std::size_t merged = ci;
    std::size_t lastTo = changes[ci].to;
    while (merged + 1 < changes.size() &&
           static_cast<long long>(changes[merged + 1].from) -
                   static_cast<long long>(lastTo) <=
               2 * kPatchDiffContext) {
      ++merged;
      lastTo = changes[merged].to;
    }
    Hunk h;
    const std::size_t ctxBefore = std::min(
        static_cast<std::size_t>(kPatchDiffContext), changes[ci].from);
    const std::size_t firstOp = changes[ci].from - ctxBefore;
    const std::size_t afterLast =
        std::min(lastTo + static_cast<std::size_t>(kPatchDiffContext),
                 ops.size());
    h.oldStart = oldAt[firstOp] + 1;
    h.newStart = newAt[firstOp] + 1;
    for (std::size_t k = firstOp; k < afterLast; ++k) {
      const char op = ops[k] == 0 ? ' ' : (ops[k] == 1 ? '-' : '+');
      h.lines.push_back({op, ops[k] == 2 ? newL[newAt[k]] : oldL[oldAt[k]]});
      if (ops[k] != 2) ++h.oldCount;
      if (ops[k] != 1) ++h.newCount;
    }
    hunks.push_back(std::move(h));
    ci = merged + 1;
  }
  return hunks;
}

}  // namespace detail

/// The unified diff for ONE file ✓ (decision 4) — "" when the contents
/// are identical ✓; otherwise `---`/`+++` headers + the hunks (context,
/// @@ numbers ✓), capped at kPatchDiffMaxFileLines with an honest
/// truncation note ✓.
inline std::string unifiedDiffFor(const std::string& path,
                                  const std::string& before,
                                  const std::string& after) {
  if (before == after) return std::string();
  using detail::diffSplit;
  const std::vector<std::string> oldL = diffSplit(before);
  const std::vector<std::string> newL = diffSplit(after);

  // The common prefix ✓.
  std::size_t pre = 0;
  while (pre < oldL.size() && pre < newL.size() && oldL[pre] == newL[pre])
    ++pre;
  // The common suffix ✓ (never overlapping the prefix).
  std::size_t suf = 0;
  while (suf + pre < oldL.size() && suf + pre < newL.size() &&
         oldL[oldL.size() - 1 - suf] == newL[newL.size() - 1 - suf])
    ++suf;

  // The mid regions ✓ + the ops (LCS when bounded, naive fallback above).
  const std::vector<std::string> oldM(oldL.begin() + pre,
                                      oldL.end() - suf);
  const std::vector<std::string> newM(newL.begin() + pre,
                                      newL.end() - suf);
  std::vector<char> midOps;
  if ((oldM.size() + 1) * (newM.size() + 1) > kPatchDiffMaxMidCells) {
    // THE FALLBACK ✓ — one naive change: every old mid line removed, every
    // new mid line added (the display degrades; the FILES are the truth ✓).
    midOps.reserve(oldM.size() + newM.size());
    midOps.assign(oldM.size(), 1);                    // all dels ✓
    midOps.insert(midOps.end(), newM.size(), 2);      // then all ins ✓
  } else {
    midOps = detail::lcsOps(oldM, newM);
  }
  // The FULL op sequence: prefix eq + mid ops + suffix eq ✓.
  std::vector<char> ops;
  ops.reserve(pre + midOps.size() + suf);
  ops.assign(pre, 0);
  ops.insert(ops.end(), midOps.begin(), midOps.end());
  ops.insert(ops.end(), suf, 0);

  // The hunks → the output lines ✓.
  std::vector<std::string> outLines;
  outLines.push_back("--- " + path);
  outLines.push_back("+++ " + path);
  for (const auto& h : detail::buildHunks(ops, oldL, newL)) {
    outLines.push_back("@@ -" + std::to_string(h.oldStart) + "," +
                       std::to_string(h.oldCount) + " +" +
                       std::to_string(h.newStart) + "," +
                       std::to_string(h.newCount) + " @@");
    for (const auto& l : h.lines) outLines.push_back(std::string(1, l.op) + l.text);
  }
  // THE CAP ✓ — bounded output + the honest note ✓.
  if (static_cast<int>(outLines.size()) > kPatchDiffMaxFileLines) {
    const std::size_t keep =
        static_cast<std::size_t>(kPatchDiffMaxFileLines) - 1;
    const std::size_t dropped = outLines.size() - keep;
    outLines.resize(keep);
    outLines.push_back("... +" + std::to_string(dropped) + " more diff lines");
  }
  std::string out;
  for (const auto& l : outLines) out += l + "\n";
  return out;
}

}  // namespace patch_ops
}  // namespace nexus

#endif  // NEXUS_PATCH_OPS_H