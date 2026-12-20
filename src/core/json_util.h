#ifndef NEXUS_JSON_UTIL_H
#define NEXUS_JSON_UTIL_H

/** @file json_util.h
 *  @brief The project's JSON primitives — RapidJSON only.
 *
 *  RapidJSON is THE JSON library (vendored at third_party/rapidjson, see
 *  its README). This header is not an abstraction layer over a second
 *  library: it exists so the two operations every call site needs — parse
 *  a root value and serialize a tree — share ONE policy instead of
 *  re-deriving it at ~50 sites.
 *
 *  THE PARSE POLICY:
 *   - `kParseStopWhenDoneFlag`: one root value, trailing content allowed.
 *     Model output legitimately carries a trailing newline, a closing
 *     code-fence backtick, or prose after the JSON; rejecting it killed
 *     valid tool-call rounds (the 2026-10-19 "premature turn end" class).
 *     NOTE: this is also why `"21 of 22 passed"` parses as the NUMBER 21 —
 *     the typed-parse gate (`parseJsonObject`) is the IsObject() check,
 *     exactly as it was under the previous reader.
 *   - `kParseIterativeFlag`: an explicit stack, not C++ recursion. The
 *     input is model output (untrusted); a hostile deep array must not
 *     overflow the thread stack.
 *
 *  THE WRITE POLICY: compact by default (no indentation), shortest
 *  round-trip doubles (`0.95`, never `0.94999999999999996` — some
 *  providers reject the long form with HTTP 400). `serializeJsonPretty`
 *  is for human-facing artifacts only (session export), never the wire.
 *
 *  LIFETIME: a `rapidjson::Value` borrows memory from the allocator of
 *  the `Document` it belongs to. A Document owns its allocator and is
 *  MOVE-ONLY (its copy constructor is private). Never store a bare Value
 *  past the Document that produced it; store the Document.
 */

#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <cstdint>
#include <string>

namespace nexus {

/// The parse flags every call site uses (see the banner). Deliberately a
/// constant: a caller that parses with different flags reintroduces the
/// trailing-content / stack-depth bugs this policy exists to prevent.
static constexpr unsigned kJsonParseFlags =
    rapidjson::kParseStopWhenDoneFlag | rapidjson::kParseIterativeFlag;

/// Parse `text` into `doc`. `doc` is reset on entry (Parse does SetNull).
/// On failure `doc` is left null and `err` (when given) names the reason.
/// An EMPTY input is a failure — never a silent null root.
inline bool parseJson(const std::string& text, rapidjson::Document& doc,
                      std::string* err = nullptr) {
  if (text.empty()) {
    if (err) *err = "empty input";
    return false;
  }
  doc.Parse<kJsonParseFlags>(text.c_str(),
                             static_cast<rapidjson::SizeType>(text.size()));
  if (doc.HasParseError()) {
    if (err) {
      *err = rapidjson::GetParseError_En(doc.GetParseError());
      *err += " (offset " + std::to_string(doc.GetErrorOffset()) + ")";
    }
    doc.SetNull();
    return false;
  }
  return true;
}

/// THE typed-parse gate: a JSON OBJECT or failure. A scalar/array root is a
/// failure, never a value that reaches member access (see the banner).
inline bool parseJsonObject(const std::string& text, rapidjson::Document& doc,
                            std::string* err = nullptr) {
  if (!parseJson(text, doc, err)) return false;
  if (!doc.IsObject()) {
    if (err) *err = "root is not a JSON object";
    doc.SetNull();
    return false;
  }
  return true;
}

/// Compact serialization — the wire form.
inline std::string serializeJson(const rapidjson::Value& v) {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> w(buf);
  v.Accept(w);
  return std::string(buf.GetString(), buf.GetSize());
}

/// Indented serialization — human-facing artifacts only.
inline std::string serializeJsonPretty(const rapidjson::Value& v) {
  rapidjson::StringBuffer buf;
  rapidjson::PrettyWriter<rapidjson::StringBuffer> w(buf);
  v.Accept(w);
  return std::string(buf.GetString(), buf.GetSize());
}

// ---- typed member reads -------------------------------------------------
// The old `v.get("k", def)` idiom returned the default only when the member
// was MISSING; a present member of the wrong type flowed on and the following
// untyped accessor threw. These helpers are type-checked: a wrong type is
// the default, never an exception. Object-only; a non-object is the default.

/// A string member, or `def` when absent/non-string.
inline std::string getString(const rapidjson::Value& v, const char* key,
                             std::string def = std::string()) {
  if (!v.IsObject()) return def;
  const auto it = v.FindMember(key);
  if (it == v.MemberEnd() || !it->value.IsString()) return def;
  return std::string(it->value.GetString(), it->value.GetStringLength());
}

/// An integer member. Accepts an integer or a double that is integral
/// (providers do emit 1.0 for 1; the old reader truncated doubles).
inline int getInt(const rapidjson::Value& v, const char* key, int def = 0) {
  if (!v.IsObject()) return def;
  const auto it = v.FindMember(key);
  if (it == v.MemberEnd()) return def;
  if (it->value.IsInt()) return it->value.GetInt();
  if (it->value.IsInt64())
    return static_cast<int>(it->value.GetInt64());
  if (it->value.IsDouble()) return static_cast<int>(it->value.GetDouble());
  return def;
}

/// A 64-bit integer member (same coercions as getInt).
inline std::int64_t getInt64(const rapidjson::Value& v, const char* key,
                             std::int64_t def = 0) {
  if (!v.IsObject()) return def;
  const auto it = v.FindMember(key);
  if (it == v.MemberEnd()) return def;
  if (it->value.IsInt64()) return it->value.GetInt64();
  if (it->value.IsDouble())
    return static_cast<std::int64_t>(it->value.GetDouble());
  return def;
}

/// A double member (accepts any numeric type).
inline double getDouble(const rapidjson::Value& v, const char* key,
                        double def = 0.0) {
  if (!v.IsObject()) return def;
  const auto it = v.FindMember(key);
  if (it == v.MemberEnd()) return def;
  if (it->value.IsNumber()) return it->value.GetDouble();
  return def;
}

/// A boolean member.
inline bool getBool(const rapidjson::Value& v, const char* key,
                    bool def = false) {
  if (!v.IsObject()) return def;
  const auto it = v.FindMember(key);
  if (it == v.MemberEnd() || !it->value.IsBool()) return def;
  return it->value.GetBool();
}

// ---- value makers -------------------------------------------------------
// Building a member needs the owning document's allocator. These return an
// rvalue so `doc.AddMember("k", makeString(s, a), a)` reads like the
// assignment idiom it replaces.

/// A string value allocated in `a`.
inline rapidjson::Value makeString(const std::string& s,
                                   rapidjson::Document::AllocatorType& a) {
  rapidjson::Value v;
  v.SetString(s.c_str(), static_cast<rapidjson::SizeType>(s.size()), a);
  return v;
}

/// An integer value.
inline rapidjson::Value makeInt(int i) {
  rapidjson::Value v;
  v.SetInt(i);
  return v;
}

/// A 64-bit integer value.
inline rapidjson::Value makeInt64(std::int64_t i) {
  rapidjson::Value v;
  v.SetInt64(i);
  return v;
}

/// A double value.
inline rapidjson::Value makeDouble(double d) {
  rapidjson::Value v;
  v.SetDouble(d);
  return v;
}

/// A boolean value.
inline rapidjson::Value makeBool(bool b) {
  rapidjson::Value v;
  v.SetBool(b);
  return v;
}

}  // namespace nexus

#endif  // NEXUS_JSON_UTIL_H
