// remember tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "core/context_manager.h"

#include <chrono>
#include <cstddef>
#include <cstring>

#include "core/json_util.h"

namespace {

using namespace nexus;
// The injected context store — published/consumed through the atomic
// helpers (the plugin-global race; tool_abi.h). The PluginOwner type has
// NO operator->, so a call straight through the injected owner does not
// compile (the trap is a compile error, not a runtime race).
nexus::PluginOwner<nexus::ContextManager> g_ctx;

/// The records listing's bounds ✓ — the row cap + the per-fact cap ✓ (the
/// manifest caps' mirror ✓: the tool output stays bounded ✓ — Task 12's
/// "bounded" ✓).
constexpr std::size_t kRecordsListCap = 64;
constexpr std::size_t kRecordsFactCap = 200;

long long rememberNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string executeRemember(const rapidjson::Value& args) {
  // THE COPY HOLDS THE REFERENCE ✓ — the object cannot be freed while
  // this call runs (the plugin-global race ✓).
  auto ctx = g_ctx.acquire();
  if (!ctx) return "Error: no persistence layer";
  const std::string action = getString(args, "action", "list");
  const std::string key = getString(args, "key");
  const std::string value = getString(args, "value");
  const std::string scopeArg = getString(args, "scope");
  const std::string scope = scopeArg.empty() ? std::string("main") : scopeArg;
  if (action == "set") {
    if (key.empty() || value.empty()) return "Error: set needs key+value";
    ctx->setMemory(scope, key, value);
    // THE RECORD STORE ✓ (the 2026-11-16 memory system redesign, phase 4
    // §4a ✓ — "remember merges, it does not append" ✓): the fact also
    // lands as a RECORD ✓ — with its sketch ✓ — so a reworded fact
    // REVISES the chain ✓ (the revision chain ✓) instead of accumulating
    // near-duplicates ✓. The KV row stays ✓ (the EXPLICIT channel ✓ —
    // always live ✓ — the injection's first section ✓).
    ctx->rememberRecord(scope, key + ": " + value, "operator", value, 1.0,
                        "open");
    return "remembered " + key + " = " + value;
  }
  if (action == "get") {
    if (key.empty()) return "Error: get needs key";
    nexus::ContextManager::MemoryEntry e;
    if (!ctx->getMemory(scope, key, &e)) return "(no memory '" + key + "')";
    return e.value;
  }
  if (action == "clear") {
    if (key.empty()) return "Error: clear needs key";
    // THE DUAL-WRITE RECONCILIATION ✓ (G7 — Task 10): clear removes BOTH
    // channels ✓ — the KV row (the explicit channel ✓) AND the record the
    // set wrote (the learned channel ✓ — with its bands ✓, deleteRecord's
    // transaction ✓). The VALUE is read FIRST ✓ (clear carries the key
    // only ✓; the KV row is deleted below ✓). The fact text is computed
    // EXACTLY as the set wrote it ✓ (key + ": " + value ✓). FAIL-OPEN ✓:
    // a missing record (or a missing KV row) never fails the clear ✓ — the
    // KV result is the report ✓. THE CROSS-SCOPE CAVEAT (documented, not
    // fought ✓ — the plan's ruling ✓): a fact written from TWO scopes
    // collapses to ONE record whose scope is the FIRST writer's ✓ — a
    // clear in the other scope finds no record (fail-open ✓); the KV rows
    // stay per-scope ✓, the record is the learned channel ✓.
    nexus::ContextManager::MemoryEntry e;
    const bool hadRow = ctx->getMemory(scope, key, &e);
    const bool kvGone = ctx->deleteMemory(scope, key);
    const std::string factValue = hadRow ? e.value : value;
    if (!factValue.empty()) {
      const std::string fact = key + ": " + factValue;
      for (const auto& r : ctx->listRecords(scope))
        if (r.fact == fact) {
          ctx->deleteRecord(r.id);
          break;
        }
    }
    return kvGone ? "cleared " + key : "(no memory '" + key + "')";
  }
  if (action == "records") {
    // THE OPERATOR REVIEW SURFACE ✓ (Task 12): the scope's chain heads ✓
    // — id prefix (forget takes it ✓), age, status, provenance, fact ✓
    // bounded ✓ (the caps above ✓).
    const auto heads = ctx->listRecordHeads(scope);
    if (heads.empty()) return "(no records)";
    const long long now = rememberNowMs();
    std::string out;
    std::size_t shown = 0;
    for (const auto& r : heads) {
      if (shown >= kRecordsListCap) break;
      long long ageDays = 0;
      if (r.updatedAt > 0) {
        const long long d = (now - r.updatedAt) / (1000LL * 60 * 60 * 24);
        ageDays = d > 0 ? d : 0;
      }
      std::string fact = r.fact;
      if (fact.size() > kRecordsFactCap)
        fact = fact.substr(0, kRecordsFactCap) + "...";
      out += "[" + r.id.substr(0, 12) + "] (age " +
             std::to_string(ageDays) + "d, " + r.status + ", " +
             r.provenance + ") " + fact + "\n";
      ++shown;
    }
    if (heads.size() > shown)
      out += "... " + std::to_string(heads.size() - shown) +
             " more record(s) omitted\n";
    return out;
  }
  if (action == "forget") {
    // THE OPERATOR REVIEW SURFACE ✓ (Task 12): delete by id prefix ✓ —
    // the exact record resolves and goes through deleteRecord ✓ (bands
    // ride ✓, the transaction ✓). Absent/ambiguous prefixes are honest ✓
    // (no silent deletes ✓).
    if (key.empty())
      return "Error: forget needs the record id prefix (key)";
    std::vector<std::string> matches;
    for (const auto& r : ctx->listRecords(scope))
      if (r.id.rfind(key, 0) == 0) matches.push_back(r.id);
    if (matches.empty()) return "no record matches '" + key + "'";
    if (matches.size() > 1)
      return "ambiguous prefix '" + key + "' — " +
             std::to_string(matches.size()) +
             " records match (extend the prefix)";
    return ctx->deleteRecord(matches[0])
               ? "forgot " + matches[0].substr(0, 12)
               : "Error: the delete failed";
  }
  if (action == "list") {
    auto rows = ctx->listMemories(scope, 64);
    if (rows.empty()) return "(no memories)";
    std::string out;
    for (const auto& r : rows) out += r.key + "\t" + r.value + "\n";
    return out;
  }
  return "Error: unknown action " + action;
}

}  // namespace

extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
  g_ctx.publish(std::move(ctx));
}
extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return executeRemember(args);
}
