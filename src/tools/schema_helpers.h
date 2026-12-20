#ifndef NEXUS_SCHEMA_HELPERS_H
#define NEXUS_SCHEMA_HELPERS_H

// JSON-Schema builder helpers shared by the tool plugins (the parameters
// documented in tools.json use the same shapes). Formerly the private
// helpers at the top of builtin_tools.cpp.
//
// Each helper returns a rapidjson::Document: the schema OWNS its tree, so a
// caller can move it into another document's allocator without the
// source's nodes going stale (a bare Value carries no allocator).

#include "core/json_util.h"

#include <string>
#include <vector>

namespace nexus {

inline rapidjson::Document strSchema(const std::string& desc) {
  rapidjson::Document s;
  s.SetObject();
  auto& alloc = s.GetAllocator();
  s.AddMember("type", makeString("string", alloc), alloc);
  s.AddMember("description", makeString(desc, alloc), alloc);
  return s;
}

inline rapidjson::Document arrOf(const std::vector<std::string>& required) {
  rapidjson::Document r;
  r.SetArray();
  auto& alloc = r.GetAllocator();
  for (const auto& q : required) r.PushBack(makeString(q, alloc), alloc);
  return r;
}

inline rapidjson::Document objSchema(const rapidjson::Value& props,
                                    const rapidjson::Value& required) {
  rapidjson::Document s;
  s.SetObject();
  auto& alloc = s.GetAllocator();
  s.AddMember("type", makeString("object", alloc), alloc);
  rapidjson::Value p;
  p.CopyFrom(props, alloc);
  s.AddMember("properties", p, alloc);
  rapidjson::Value r;
  r.CopyFrom(required, alloc);
  s.AddMember("required", r, alloc);
  return s;
}

}  // namespace nexus

#endif  // NEXUS_SCHEMA_HELPERS_H
