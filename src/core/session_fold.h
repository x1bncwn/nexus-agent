#ifndef NEXUS_SESSION_FOLD_H
#define NEXUS_SESSION_FOLD_H

/** @file session_fold.h
 *  @brief The typed session log's event shape, and the FOLD that turns the
 *         log into the model-visible surface.
 *
 *  The session's durable record becomes a TYPED EVENT LOG (dsh's
 *  `SessionEventMap`): one row per event, append-only, with the seqs
 *  contiguous per session. The model's context is a FOLD over that log
 *  (the surface) — not a table of rows.
 *
 *  This header is dependency-free on purpose: the fold is pure logic (the
 *  same seam as `context_compaction.h`), so it can be unit-tested without
 *  SQLite and without jsoncpp. The ContextManager includes it for the
 *  event shape and hands the fold plain rows.
 */

#include <string>
#include <vector>

namespace nexus {

/// One typed event: the log's row.
///
/// `seq` is contiguous per session, starting at 0 (dsh's `SessionSeq`).
/// `type` is the vocabulary's type (e.g. "user/message", "tool/result").
/// `data` is the kind-specific JSON payload.
/// `ts` is the epoch milliseconds.
struct SessionEvent {
  long long seq = 0;
  std::string type;
  std::string data;
  long long ts = 0;
};

/// The surface event's payload: the `surfaceOp` FIRST, then the
/// serialized body. jsoncpp sorts an object's own keys, so the op cannot
/// be the body's first member — and the fold reads the FIRST match (a
/// match inside the content must never shadow the real one).
inline std::string surfacePayload(const std::string& bodyJson) {
  if (bodyJson.size() < 2) return "{\"surfaceOp\":\"append\"}";
  return "{\"surfaceOp\":\"append\"," + bodyJson.substr(1);
}

/// The surface's node: one event that survived the fold.
struct SurfaceNode {
  long long seq = 0;
  std::string type;
  std::string data;
};

/// The fold's result.
struct FoldResult {
  std::vector<SurfaceNode> nodes;       // the surface, in order
  std::vector<long long> shadowedSeqs;  // the seqs the replacements dropped
  bool ok = true;
  std::string error;
};

/// The vocabulary's SURFACE family (dsh's five types): the events the
/// model can see. Everything else (the lifecycle, the tool calls, the
/// request headers, the compaction bracket) is LOG-ONLY: the token meter
/// and the capture read it, the surface never does.
inline bool isSurfaceEventType(const std::string& type) {
  return type == "system/message" || type == "developer/message" ||
         type == "user/message" || type == "assistant/message" ||
         type == "tool/result";
}

/// Read the number after `"key":` in the payload. The FIRST occurrence
/// wins — the writer puts `surfaceOp` first in a surface event's payload,
/// so a match inside the content can never shadow the real one.
inline bool jsonNumber(const std::string& s, const std::string& key,
                        long long& out) {
  const std::string pat = "\"" + key + "\"";
  const std::size_t at = s.find(pat);
  if (at == std::string::npos) return false;
  std::size_t p = s.find(':', at + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
  bool neg = false;
  if (p < s.size() && (s[p] == '-' || s[p] == '+')) {
    neg = (s[p] == '-');
    ++p;
  }
  if (p >= s.size() || s[p] < '0' || s[p] > '9') return false;
  long long v = 0;
  while (p < s.size() && s[p] >= '0' && s[p] <= '9') {
    v = v * 10 + (s[p] - '0');
    ++p;
  }
  out = neg ? -v : v;
  return true;
}

/// Read the string after `"key":"` in the payload (the first occurrence).
inline bool jsonString(const std::string& s, const std::string& key,
                       std::string& out) {
  const std::string pat = "\"" + key + "\"";
  const std::size_t at = s.find(pat);
  if (at == std::string::npos) return false;
  std::size_t p = s.find(':', at + pat.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
  if (p >= s.size() || s[p] != '"') return false;
  ++p;
  const std::size_t end = s.find('"', p);
  if (end == std::string::npos) return false;
  out = s.substr(p, end - p);
  return true;
}

/// The surface operation an event carries.
struct SurfaceOp {
  enum class Kind { Append, Replace, Unknown };
  Kind kind = Kind::Append;
  long long startSeq = 0;
  long long endSeq = 0;
};

/// Read the event's surfaceOp. `present` says whether the payload carries
/// one at all (no surfaceOp = an append). The op is either a STRING
/// ("append") or an OBJECT ({"op":"replace","startSeq":N,"endSeq":N}).
inline SurfaceOp readSurfaceOp(const std::string& data, bool& present) {
  SurfaceOp op;
  present = false;
  const std::string pat = "\"surfaceOp\"";
  const std::size_t at = data.find(pat);
  if (at == std::string::npos) return op;  // no surfaceOp -> an append
  present = true;
  std::size_t p = data.find(':', at + pat.size());
  if (p == std::string::npos) {
    op.kind = SurfaceOp::Kind::Unknown;
    return op;
  }
  ++p;
  while (p < data.size() && (data[p] == ' ' || data[p] == '\t')) ++p;
  if (p < data.size() && data[p] == '{') {
    // The object form. The writer puts the surfaceOp FIRST, so the inner
    // "op" is the first one in the payload.
    op.kind = SurfaceOp::Kind::Replace;
    std::string name;
    if (!jsonString(data, "op", name) || name != "replace")
      op.kind = SurfaceOp::Kind::Unknown;
    jsonNumber(data, "startSeq", op.startSeq);
    jsonNumber(data, "endSeq", op.endSeq);
    return op;
  }
  // The string form.
  std::string name;
  if (!jsonString(data, "surfaceOp", name) || name != "append")
    op.kind = SurfaceOp::Kind::Unknown;
  return op;
}

/// The fold: the log -> the model-visible surface.
///
/// A surface event with `surfaceOp: "append"` (the default) pushes its
/// node. A surface event with `surfaceOp: {op:"replace", startSeq, endSeq}`
/// splices that range out of the surface and takes its place — the
/// shadowed rows stay in the LOG (the compaction never deletes anything).
///
/// A replacement whose endpoints are not both in the CURRENT surface is
/// REJECTED: the fold stops there and says why (dsh: "a replacement's
/// endpoints must exist in the current surface" — the surface order is
/// authoritative).
///
/// Log-only events change nothing (the token meter and the capture read
/// them).
inline FoldResult foldSession(const std::vector<SessionEvent>& events) {
  FoldResult result;
  for (const auto& ev : events) {
    if (!isSurfaceEventType(ev.type)) continue;  // log-only
    bool hasOp = false;
    const SurfaceOp op = readSurfaceOp(ev.data, hasOp);
    if (!hasOp || op.kind == SurfaceOp::Kind::Append) {
      result.nodes.push_back(SurfaceNode{ev.seq, ev.type, ev.data});
      continue;
    }
    if (op.kind != SurfaceOp::Kind::Replace) {
      result.ok = false;
      result.error = "event " + std::to_string(ev.seq) +
                     ": the surfaceOp is neither an append nor a replacement";
      return result;
    }
    // Both endpoints must be in the CURRENT surface.
    const long long startSeq = op.startSeq;
    const long long endSeq = op.endSeq;
    std::size_t first = result.nodes.size(), last = result.nodes.size();
    for (std::size_t i = 0; i < result.nodes.size(); ++i) {
      if (result.nodes[i].seq == startSeq && first == result.nodes.size())
        first = i;
      if (result.nodes[i].seq == endSeq && last == result.nodes.size())
        last = i;
    }
    if (first == result.nodes.size() || last == result.nodes.size() ||
        first > last) {
      result.ok = false;
      result.error = "event " + std::to_string(ev.seq) +
                     ": the replacement's range is not in the surface";
      return result;
    }
    for (std::size_t i = first; i <= last; ++i)
      result.shadowedSeqs.push_back(result.nodes[i].seq);
    result.nodes.erase(result.nodes.begin() + static_cast<long>(first),
                       result.nodes.begin() + static_cast<long>(last) + 1);
    result.nodes.insert(result.nodes.begin() + static_cast<long>(first),
                        SurfaceNode{ev.seq, ev.type, ev.data});
  }
  return result;
}

}  // namespace nexus

#endif  // NEXUS_SESSION_FOLD_H
