// subagent_status tool plugin — the ONLY tool path is dynamic (tool_abi.h
// + tools/tools.json; qt-irc-test tool_manager port). Schema and
// description live in tools/tools.json; this file carries execution only.
//
// WHAT IT IS: the main agent's window into the children it launched —
// their STATE (queued/running/settled/failed/cancelled) and, for one
// named child, the text it has streamed so far.
//
// WHY IT EXISTS: the `history` tool was the accidental back door for this
// question (the model read the session transcript to learn what a child
// had done) and it was the crash trigger — see
// plans/reference-notes/plugin-abi-shared-ptr-race.md. This tool answers
// the question DIRECTLY, from the runner's in-memory registry, bounded.
//
// THREADING: tool_execute runs on the WORKER thread — the same thread
// that owns the runner and mutates its registry. The read is therefore
// same-thread and needs no lock.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "tools/subagent.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

#include "core/json_util.h"
#include "core/logger.hpp"

namespace {

// The runner — published/consumed through the atomic helpers (the
// plugin-global race; tool_abi.h).
// The injected subagent runner — published/consumed through the atomic
// helpers (the plugin-global race; tool_abi.h). The PluginOwner type has
// NO operator->, so a call straight through the injected owner does not
// compile (the trap is a compile error, not a runtime race).
nexus::PluginOwner<nexus::SubagentRunner> g_runner;

/// The SUMMARY's row cap — the answer is BOUNDED by construction: the
/// model sees at most this many rows plus a "+N more" line, whatever the
/// registry holds.
constexpr std::size_t kMaxSummaryRows = 32;
/// The rendered description's cap (the stored one is capped too — see
/// SubagentRunner::registerStatus).
constexpr std::size_t kMaxRenderedDescription = 120;
/// The `child_session` argument's cap — an id is a session name, never a
/// paragraph.
constexpr std::size_t kMaxChildSessionLen = 256;

/// Truncate for display (the tail marker keeps the cut visible).
std::string truncateForRender(const std::string& text,
                              std::size_t cap) {
  if (text.size() <= cap) return text;
  if (cap <= 3) return text.substr(0, cap);
  return text.substr(0, cap - 3) + "...";
}

/// Render one child's row: the compact summary form.
std::string renderRow(const nexus::SubagentRunner::ChildStatus& s) {
  std::ostringstream out;
  out << s.childSession << "\t" << s.state << "\t" << s.elapsedMs << "ms\t"
      << s.tokensIn << "/" << s.tokensOut << " tok\t"
      << truncateForRender(s.description, kMaxRenderedDescription);
  return out.str();
}

/// Render one child's DETAIL: the summary plus its progress tail.
std::string renderDetail(const nexus::SubagentRunner::ChildStatus& s) {
  std::string out = renderRow(s);
  out += "\nprogress:\n";
  out += s.progress.empty() ? "(nothing streamed yet)" : s.progress;
  if (!s.progress.empty() && s.progress.back() != '\n') out += "\n";
  return out;
}

std::string executeStatus(const rapidjson::Value& args) {
  // THE COPY HOLDS THE REFERENCE (the plugin-global race) — the runner
  // cannot be freed while this call runs.
  auto runner = g_runner.acquire();
  if (!runner) return "Error: subagent runtime unavailable";

  // THE ARGUMENT: absent = the SUMMARY; present = the DETAIL. The
  // manifest's schema validation is OPTIONAL (valijson may be absent),
  // so the plugin validates its own argument: a present non-string, an
  // empty id, or an oversized id is an ERROR — never a silent summary
  // (the model would think it asked for a child and got the list).
  std::string wanted;
  bool haveWanted = false;
  if (args.IsObject()) {
    const auto it = args.FindMember("child_session");
    if (it != args.MemberEnd()) {
      if (!it->value.IsString())
        return "Error: child_session must be a string";
      wanted.assign(it->value.GetString(), it->value.GetStringLength());
      if (wanted.empty()) return "Error: child_session must not be empty";
      if (wanted.size() > kMaxChildSessionLen)
        return "Error: child_session is too long";
      haveWanted = true;
    }
  }

  // THE PROGRESS COPY IS OPTIONAL: the summary never needs the 4 KiB
  // tails — copying them for every child would make the answer's cost
  // O(children x 4 KiB) for nothing.
  const auto rows = runner->statusSnapshot(/*withProgress=*/haveWanted);

  if (!haveWanted) {
    // THE SUMMARY: the NEWEST rows, at most kMaxSummaryRows ✓ (the
    // answer's bound), plus an honest count of what did not fit.
    if (rows.empty()) return "(no subagents)";
    const std::size_t shown =
        rows.size() > kMaxSummaryRows ? kMaxSummaryRows : rows.size();
    std::string out =
        "subagents (" + std::to_string(rows.size()) + ", newest " +
        std::to_string(shown) + "):\n";
    for (std::size_t i = rows.size() - shown; i < rows.size(); ++i)
      out += renderRow(rows[i]) + "\n";
    if (shown < rows.size())
      out += "... " + std::to_string(rows.size() - shown) + " older child(ren)\n";
    return out;
  }

  // THE DETAIL: the named child, with its progress tail.
  for (const auto& s : rows) {
    if (s.childSession != wanted) continue;
    return renderDetail(s);
  }
  // THE HONEST MISS — the id is NAMED, even when the registry is empty
  // (the model asked for a specific child; "no subagents" would not say
  // whether the id was wrong or the registry was). Then the known ids,
  // so the model can correct itself.
  std::string out = "(no such child: " + wanted + ")\n";
  if (!rows.empty()) {
    out += "known children:\n";
    const std::size_t shown =
        rows.size() > kMaxSummaryRows ? kMaxSummaryRows : rows.size();
    for (std::size_t i = rows.size() - shown; i < rows.size(); ++i)
      out += renderRow(rows[i]) + "\n";
  }
  return out;
}

}  // namespace

extern "C" void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner) {
  g_runner.publish(std::move(runner));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return executeStatus(args);
}
