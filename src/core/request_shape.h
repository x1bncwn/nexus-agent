#ifndef NEXUS_REQUEST_SHAPE_H
#define NEXUS_REQUEST_SHAPE_H

/** @file request_shape.h
 *  @brief The request's shape in one line (the operator's observability).
 *
 *  WHAT IT REPORTS: the message count ✓, the roles ✓, and the SEED's
 *  identity when the request carries one ✓ (the format id ✓, the fact
 *  count ✓, whether the parent's checkpoint rode along ✓, the digest's
 *  head ✓). The seed's identity comes from the PROJECTION's structured
 *  fields ✓ — lifted from the seed event's payload ✓ — never matched out
 *  of a message's text ✓ (the operator's ruling: structured data, not
 *  flaky string matching ✓).
 *
 *  The rule is header-only and pure: the line is unit-tested without a
 *  client, a provider or a network (tests/test_request_shape.cpp).
 */

#include "core/json_util.h"

#include <string>
#include <vector>

#include "core/session_projection.h"

namespace nexus {

/// The seed digest's head — the line stays readable ✓ (the full digest
/// lives in the seed event ✓).
inline constexpr std::size_t kRequestShapeDigestChars = 12;

/// The request's shape, in one line.
///
/// `shipped` is the request's message array (the wire's ✓ — the fold plus
/// the appended task ✓); `projected` is the fold's projection (the seed's
/// structured descriptor lives there ✓). A request with no seed reports
/// `seed=absent` ✓.
inline std::string requestShapeSummary(
    const rapidjson::Value& shipped,
    const std::vector<nexus::ProjectedMessage>& projected) {
  std::string roles;
  if (shipped.IsArray()) {
    for (const auto& m : shipped.GetArray()) {
      if (!m.IsObject() || !m.HasMember("role")) continue;
      if (!roles.empty()) roles += ",";
      roles += getString(m, "role");
    }
  }
  std::string out = "msgs=" + std::to_string(shipped.IsArray() ? shipped.Size() : 0) +
                    " roles=[" + roles + "] seed=";
  // THE SEED (structured ✓ — the projection's fields ✓).
  const nexus::ProjectedMessage* seed = nullptr;
  for (const auto& m : projected) {
    if (!m.seedFormat.empty()) {
      seed = &m;
      break;
    }
  }
  if (!seed) return out + "absent";
  out += seed->seedFormat + " facts=" + std::to_string(seed->seedFacts);
  if (seed->seedHasCheckpoint) out += " checkpoint=yes";
  out += " digest=" + seed->seedDigest.substr(
                            0, kRequestShapeDigestChars);
  return out;
}

}  // namespace nexus

#endif  // NEXUS_REQUEST_SHAPE_H
