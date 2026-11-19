// The REQUEST-SHAPE line (2026-11-19 — the single child path): what the
// request carries, in one line — the message count ✓, the roles ✓, and
// the SEED's identity ✓ (the format id ✓, the fact count ✓, whether the
// parent's checkpoint rode along ✓, the digest ✓).
//
// The seed's identity comes from the PROJECTION's STRUCTURED fields ✓ —
// lifted from the seed event's payload ✓ — never matched out of the
// message's text ✓. Pure logic (header-only) — no DB, no network.
#include "core/request_shape.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  // THE SHIPPED REQUEST (what the wire carries) + the projection (the
  // fold's structured seed descriptor).
  {
    Json::Value shipped(Json::arrayValue);
    shipped.append(Json::Value(Json::objectValue));
    shipped[0]["role"] = "system";
    shipped.append(Json::Value(Json::objectValue));
    shipped[1]["role"] = "user";

    std::vector<nexus::ProjectedMessage> projected;
    nexus::ProjectedMessage seed;
    seed.role = "user";
    seed.content = "[seed nexus-seed-v1 — the parent's durable context]";
    seed.seedFormat = "nexus-seed-v1";
    seed.seedFacts = 3;
    seed.seedHasCheckpoint = true;
    seed.seedDigest = "deadbeefcafe";
    projected.push_back(seed);

    const std::string line = nexus::requestShapeSummary(shipped, projected);
    CHECK(line.find("msgs=2") != std::string::npos);
    CHECK(line.find("roles=[system,user]") != std::string::npos);
    CHECK(line.find("seed=nexus-seed-v1 facts=3 checkpoint=yes "
                    "digest=deadbeefcafe") != std::string::npos);
  }

  // NO SEED (an empty parent ✓ — the seed text is empty by contract ✓):
  // the line says so ✓.
  {
    Json::Value shipped(Json::arrayValue);
    shipped.append(Json::Value(Json::objectValue));
    shipped[0]["role"] = "system";
    shipped.append(Json::Value(Json::objectValue));
    shipped[1]["role"] = "user";

    const std::string line =
        nexus::requestShapeSummary(shipped, std::vector<nexus::ProjectedMessage>());
    CHECK(line.find("seed=absent") != std::string::npos);
    CHECK(line.find("msgs=2") != std::string::npos);
    CHECK(line.find("roles=[system,user]") != std::string::npos);
  }

  // The digest is BOUNDED (the line stays readable ✓ — the full digest
  // lives in the seed event ✓).
  {
    Json::Value shipped(Json::arrayValue);
    std::vector<nexus::ProjectedMessage> projected;
    nexus::ProjectedMessage seed;
    seed.seedFormat = "nexus-seed-v1";
    seed.seedFacts = 1;
    seed.seedDigest = "0123456789abcdef0123";
    projected.push_back(seed);
    const std::string line = nexus::requestShapeSummary(shipped, projected);
    CHECK(line.find("digest=0123456789ab") != std::string::npos);
    CHECK(line.find("0123456789abcdef") == std::string::npos);
  }

  if (failures == 0) std::printf("PASS: test_request_shape\n");
  return failures == 0 ? 0 : 1;
}
