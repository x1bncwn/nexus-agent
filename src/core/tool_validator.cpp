#include "tool_validator.h"
#include "tool_logger.hpp"
#include <regex>

#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/rapidjson_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace nexus {

ToolValidator::ToolValidator() : hasValijson_(false) {
#ifdef HAVE_VALIJSON
  hasValijson_ = true;
#endif
}

ToolValidator::~ToolValidator() = default;

bool ToolValidator::loadSchemas(const rapidjson::Value& toolsConfig) {
  if (!toolsConfig.IsObject() || !toolsConfig.HasMember("tools") ||
      !toolsConfig["tools"].IsArray()) {
    tool::Logger::log("Invalid tools config: missing 'tools' array", tool::ERROR, "toolvalidator");
    return false;
  }

  schemas_.clear();
  int loaded = 0;

  for (const auto& item : toolsConfig["tools"].GetArray()) {
    std::string name = getString(item, "name");
    if (!item.IsObject() || !item.HasMember("parameters")) {
      if (name.empty()) {
        tool::Logger::log("Skipping tool with missing name", tool::WARN, "toolvalidator");
        continue;
      }
      tool::Logger::log("Tool " + name + " has no parameters schema", tool::WARN, "toolvalidator");
      continue;
    }
    const rapidjson::Value& parameters = item["parameters"];

    if (name.empty()) {
      tool::Logger::log("Skipping tool with missing name", tool::WARN, "toolvalidator");
      continue;
    }

    if (!parameters.IsObject()) {
      tool::Logger::log("Tool " + name + " has no parameters schema", tool::WARN, "toolvalidator");
      continue;
    }

    schemas_[name] = extractSchema(parameters);
    loaded++;
  }

  tool::Logger::log("Loaded " + std::to_string(loaded) + " tool schemas for validation", tool::INFO, "toolvalidator");
  return true;
}

ToolValidator::ToolSchema ToolValidator::extractSchema(const rapidjson::Value& parameters) const {
  ToolSchema schema;
  schema.schema.CopyFrom(parameters, schema.schema.GetAllocator());

  // Extract required fields
  if (parameters.IsObject() && parameters.HasMember("required") &&
      parameters["required"].IsArray()) {
    for (const auto& req : parameters["required"].GetArray()) {
      if (req.IsString()) {
        schema.required.emplace_back(req.GetString(), req.GetStringLength());
      }
    }
  }

  // Extract properties
  if (parameters.IsObject() && parameters.HasMember("properties") &&
      parameters["properties"].IsObject()) {
    schema.properties.CopyFrom(parameters["properties"],
                               schema.properties.GetAllocator());
  }
  return schema;
}

std::string ToolValidator::validateAgainst(const std::string& toolName,
                                           const ToolSchema& schema,
                                           const rapidjson::Value& args) const {
  std::string error;

  // Check required fields
  if (!schema.required.empty()) {
    error = checkRequired(args, schema.required, "");
    if (!error.empty()) {
      return "Tool '" + toolName + "': " + error;
    }
  }

  // Validate each provided argument against properties
  if (schema.properties.IsObject() && args.IsObject()) {
    for (auto it = args.MemberBegin(); it != args.MemberEnd(); ++it) {
      const std::string argName(it->name.GetString(),
                                it->name.GetStringLength());
      const auto prop = schema.properties.FindMember(it->name);
      if (prop != schema.properties.MemberEnd()) {
        error = validateValue(it->value, prop->value, argName);
        if (!error.empty()) {
          return "Tool '" + toolName + "': parameter '" + argName + "': " + error;
        }
      }
      // Note: we don't error on extra properties (like JSON Schema additionalProperties: true by default)
    }
  }

#ifdef HAVE_VALIJSON
  // If valijson is available, do full schema validation
  try {
    valijson::Schema valijsonSchema;
    valijson::SchemaParser parser;
    valijson::adapters::RapidJsonAdapter adapter(schema.schema);
    parser.populateSchema(adapter, valijsonSchema);

    valijson::adapters::RapidJsonAdapter argsAdapter(args);
    valijson::ValidationResults results;
    valijson::Validator validator;

    if (!validator.validate(valijsonSchema, argsAdapter, &results)) {
      std::string errMsg = "Schema validation failed: ";
      for (const auto& err : results) {
        errMsg += err.description + "; ";
      }
      return "Tool '" + toolName + "': " + errMsg;
    }
  } catch (const std::exception& e) {
    tool::Logger::log("Valijson validation error for " + toolName + ": " + e.what(), tool::ERROR, "toolvalidator");
    // Fall back to basic validation above
  }
#endif
  return "";
}

std::string ToolValidator::validate(const std::string& toolName,
                                    const rapidjson::Value& args) const {
  if (!isAvailable()) {
    return ""; // Validation disabled
  }

  auto it = schemas_.find(toolName);
  if (it == schemas_.end()) {
    return ""; // No schema for this tool, skip validation
  }

  return validateAgainst(toolName, it->second, args);
}

std::string ToolValidator::validateWithSchema(const std::string& toolName,
                                              const rapidjson::Value& parameters,
                                              const rapidjson::Value& args) const {
  if (!isAvailable() || !parameters.IsObject()) {
    return ""; // Validation disabled / no schema to check against
  }
  // M11: virtual schemas come from EXTERNAL MCP servers — untrusted
  // input. Regex `pattern` keywords are dropped for them: std::regex on a
  // hostile pattern (catastrophic backtracking) stalls the worker with no
  // deadline. Type/required/properties checks still apply; plugin
  // (manifest) schemas keep full validation — they ship with the repo.
  rapidjson::Document sanitized;
  sanitized.CopyFrom(parameters, sanitized.GetAllocator());
  if (sanitized.IsObject() && sanitized.HasMember("properties") &&
      sanitized["properties"].IsObject()) {
    rapidjson::Value& props = sanitized["properties"];
    for (auto it = props.MemberBegin(); it != props.MemberEnd(); ++it) {
      // Drop ONLY the regex keyword; the property itself must survive or
      // `additionalProperties:false` would reject every real argument.
      if (it->value.IsObject() && it->value.HasMember("pattern"))
        it->value.RemoveMember("pattern");
    }
  }
  return validateAgainst(toolName, extractSchema(sanitized), args);
}

bool ToolValidator::isAvailable() const {
  return hasValijson_ || !schemas_.empty();
}

std::string ToolValidator::validateValue(const rapidjson::Value& value,
                                         const rapidjson::Value& propSchema,
                                         const std::string& path) const {
  if (!propSchema.IsObject()) {
    return "";
  }

  // Check type
  if (propSchema.HasMember("type") && propSchema["type"].IsString()) {
    std::string expectedType(propSchema["type"].GetString(),
                             propSchema["type"].GetStringLength());

    if (expectedType == "string") {
      if (!value.IsString()) {
        return path + " must be a string";
      }
      const std::string valueStr(value.GetString(), value.GetStringLength());
      // Check min/max length
      if (propSchema.HasMember("minLength") && propSchema["minLength"].IsInt()) {
        int minLen = propSchema["minLength"].GetInt();
        if (static_cast<int>(valueStr.length()) < minLen) {
          return path + " must be at least " + std::to_string(minLen) + " characters";
        }
      }
      if (propSchema.HasMember("maxLength") && propSchema["maxLength"].IsInt()) {
        int maxLen = propSchema["maxLength"].GetInt();
        if (static_cast<int>(valueStr.length()) > maxLen) {
          return path + " must be at most " + std::to_string(maxLen) + " characters";
        }
      }
      // Check pattern (regex)
      if (propSchema.HasMember("pattern") && propSchema["pattern"].IsString()) {
        try {
          std::regex pattern(std::string(propSchema["pattern"].GetString(),
                                         propSchema["pattern"].GetStringLength()));
          if (!std::regex_match(valueStr, pattern)) {
            return path + " does not match required pattern";
          }
        } catch (const std::regex_error& e) {
          tool::Logger::log("Invalid regex pattern: " + std::string(e.what()), tool::ERROR, "toolvalidator");
        }
      }
      // Check enum
      if (propSchema.HasMember("enum") && propSchema["enum"].IsArray()) {
        bool found = false;
        for (const auto& enumVal : propSchema["enum"].GetArray()) {
          if (enumVal.IsString() && valueStr == std::string(enumVal.GetString(),
                                                            enumVal.GetStringLength())) {
            found = true;
            break;
          }
        }
        if (!found) {
          return path + " must be one of the allowed values";
        }
      }
    } else if (expectedType == "integer" || expectedType == "number") {
      if (!value.IsNumber()) {
        return path + " must be a number";
      }
      const bool integral = value.IsInt() || value.IsUint() ||
                            value.IsInt64() || value.IsUint64();
      if (expectedType == "integer" && !integral) {
        return path + " must be an integer";
      }
      // Check minimum
      if (propSchema.HasMember("minimum") && propSchema["minimum"].IsNumber()) {
        double min = propSchema["minimum"].GetDouble();
        if (value.GetDouble() < min) {
          return path + " must be at least " + std::to_string(min);
        }
      }
      if (propSchema.HasMember("maximum") && propSchema["maximum"].IsNumber()) {
        double max = propSchema["maximum"].GetDouble();
        if (value.GetDouble() > max) {
          return path + " must be at most " + std::to_string(max);
        }
      }
    } else if (expectedType == "boolean") {
      if (!value.IsBool()) {
        return path + " must be a boolean";
      }
    } else if (expectedType == "array") {
      if (!value.IsArray()) {
        return path + " must be an array";
      }
      if (propSchema.HasMember("minItems") && propSchema["minItems"].IsInt()) {
        int minItems = propSchema["minItems"].GetInt();
        if (static_cast<int>(value.Size()) < minItems) {
          return path + " must have at least " + std::to_string(minItems) + " items";
        }
      }
      if (propSchema.HasMember("maxItems") && propSchema["maxItems"].IsInt()) {
        int maxItems = propSchema["maxItems"].GetInt();
        if (static_cast<int>(value.Size()) > maxItems) {
          return path + " must have at most " + std::to_string(maxItems) + " items";
        }
      }
    } else if (expectedType == "object") {
      if (!value.IsObject()) {
        return path + " must be an object";
      }
    }
  }

  return "";
}

std::string ToolValidator::checkRequired(const rapidjson::Value& args,
                                         const std::vector<std::string>& required,
                                         const std::string& path) const {
  for (const auto& req : required) {
    if (!args.IsObject() || !args.HasMember(req.c_str())) {
      return "missing required parameter: " + req;
    }
    const auto it = args.FindMember(req.c_str());
    // Check that it's not null
    if (it->value.IsNull()) {
      return "parameter '" + req + "' cannot be null";
    }
  }
  return "";
}

} // namespace nexus
