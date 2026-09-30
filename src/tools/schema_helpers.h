#ifndef NEXUS_SCHEMA_HELPERS_H
#define NEXUS_SCHEMA_HELPERS_H

// JSON-Schema builder helpers shared by the tool plugins (the parameters
// documented in tools.json use the same shapes). Formerly the private
// helpers at the top of builtin_tools.cpp.

#include <json/json.h>
#include <string>
#include <vector>

namespace nexus {

inline Json::Value strSchema(const std::string& desc) {
  Json::Value s;
  s["type"] = "string";
  s["description"] = desc;
  return s;
}

inline Json::Value arrOf(const std::vector<std::string>& required) {
  Json::Value r(Json::arrayValue);
  for (const auto& q : required) r.append(q);
  return r;
}

inline Json::Value objSchema(Json::Value props, Json::Value required) {
  Json::Value s;
  s["type"] = "object";
  s["properties"] = std::move(props);
  s["required"] = std::move(required);
  return s;
}

}  // namespace nexus

#endif  // NEXUS_SCHEMA_HELPERS_H
