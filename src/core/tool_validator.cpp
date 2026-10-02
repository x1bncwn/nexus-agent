#include "tool_validator.h"
#include "tool_logger.hpp"
#include <regex>

#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/jsoncpp_adapter.hpp>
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

bool ToolValidator::loadSchemas(const Json::Value& toolsConfig) {
  if (!toolsConfig.isMember("tools") || !toolsConfig["tools"].isArray()) {
    tool::Logger::log("Invalid tools config: missing 'tools' array", tool::ERROR, "toolvalidator");
    return false;
  }

  schemas_.clear();
  int loaded = 0;

  for (const auto& item : toolsConfig["tools"]) {
    std::string name = item.get("name", "").asString();
    Json::Value parameters = item["parameters"];

    if (name.empty()) {
      tool::Logger::log("Skipping tool with missing name", tool::WARN, "toolvalidator");
      continue;
    }

    if (!parameters.isObject()) {
      tool::Logger::log("Tool " + name + " has no parameters schema", tool::WARN, "toolvalidator");
      continue;
    }

    schemas_[name] = extractSchema(parameters);
    loaded++;
  }

  tool::Logger::log("Loaded " + std::to_string(loaded) + " tool schemas for validation", tool::INFO, "toolvalidator");
  return true;
}

ToolValidator::ToolSchema ToolValidator::extractSchema(const Json::Value& parameters) const {
  ToolSchema schema;
  schema.schema = parameters;

  // Extract required fields
  if (parameters.isMember("required") && parameters["required"].isArray()) {
    for (const auto& req : parameters["required"]) {
      if (req.isString()) {
        schema.required.push_back(req.asString());
      }
    }
  }

  // Extract properties
  if (parameters.isMember("properties") && parameters["properties"].isObject()) {
    schema.properties = parameters["properties"];
  }
  return schema;
}

std::string ToolValidator::validateAgainst(const std::string& toolName,
                                           const ToolSchema& schema,
                                           const Json::Value& args) const {
  std::string error;

  // Check required fields
  if (!schema.required.empty()) {
    error = checkRequired(args, schema.required, "");
    if (!error.empty()) {
      return "Tool '" + toolName + "': " + error;
    }
  }

  // Validate each provided argument against properties
  if (!schema.properties.isNull() && args.isObject()) {
    for (const auto& argName : args.getMemberNames()) {
      const Json::Value& argValue = args[argName];
      if (schema.properties.isMember(argName)) {
        error = validateValue(argValue, schema.properties[argName], argName);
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
    valijson::adapters::JsonCppAdapter adapter(schema.schema);
    parser.populateSchema(adapter, valijsonSchema);

    valijson::adapters::JsonCppAdapter argsAdapter(const_cast<Json::Value&>(args));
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

std::string ToolValidator::validate(const std::string& toolName, const Json::Value& args) const {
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
                                              const Json::Value& parameters,
                                              const Json::Value& args) const {
  if (!isAvailable() || !parameters.isObject()) {
    return ""; // Validation disabled / no schema to check against
  }
  // M11: virtual schemas come from EXTERNAL MCP servers — untrusted
  // input. Regex `pattern` keywords are dropped for them: std::regex on a
  // hostile pattern (catastrophic backtracking) stalls the worker with no
  // deadline. Type/required/properties checks still apply; plugin
  // (manifest) schemas keep full validation — they ship with the repo.
  Json::Value sanitized = parameters;
  if (sanitized.isObject() && sanitized.isMember("properties") &&
      sanitized["properties"].isObject()) {
    for (const auto& propName :
         sanitized["properties"].getMemberNames()) {
      Json::Value& prop = sanitized["properties"][propName];
      if (prop.isObject() && prop.isMember("pattern"))
        prop.removeMember("pattern");
    }
  }
  return validateAgainst(toolName, extractSchema(sanitized), args);
}

bool ToolValidator::isAvailable() const {
  return hasValijson_ || !schemas_.empty();
}

std::string ToolValidator::validateValue(const Json::Value& value, const Json::Value& propSchema,
                                         const std::string& path) const {
  if (!propSchema.isObject()) {
    return "";
  }

  // Check type
  if (propSchema.isMember("type") && propSchema["type"].isString()) {
    std::string expectedType = propSchema["type"].asString();

    if (expectedType == "string") {
      if (!value.isString()) {
        return path + " must be a string";
      }
      // Check min/max length
      if (propSchema.isMember("minLength") && propSchema["minLength"].isInt()) {
        int minLen = propSchema["minLength"].asInt();
        if (static_cast<int>(value.asString().length()) < minLen) {
          return path + " must be at least " + std::to_string(minLen) + " characters";
        }
      }
      if (propSchema.isMember("maxLength") && propSchema["maxLength"].isInt()) {
        int maxLen = propSchema["maxLength"].asInt();
        if (static_cast<int>(value.asString().length()) > maxLen) {
          return path + " must be at most " + std::to_string(maxLen) + " characters";
        }
      }
      // Check pattern (regex)
      if (propSchema.isMember("pattern") && propSchema["pattern"].isString()) {
        try {
          std::regex pattern(propSchema["pattern"].asString());
          if (!std::regex_match(value.asString(), pattern)) {
            return path + " does not match required pattern";
          }
        } catch (const std::regex_error& e) {
          tool::Logger::log("Invalid regex pattern: " + std::string(e.what()), tool::ERROR, "toolvalidator");
        }
      }
      // Check enum
      if (propSchema.isMember("enum") && propSchema["enum"].isArray()) {
        bool found = false;
        for (const auto& enumVal : propSchema["enum"]) {
          if (enumVal.asString() == value.asString()) {
            found = true;
            break;
          }
        }
        if (!found) {
          return path + " must be one of the allowed values";
        }
      }
    } else if (expectedType == "integer" || expectedType == "number") {
      if (!value.isNumeric()) {
        return path + " must be a number";
      }
      if (expectedType == "integer" && !value.isIntegral()) {
        return path + " must be an integer";
      }
      // Check minimum
      if (propSchema.isMember("minimum") && propSchema["minimum"].isNumeric()) {
        double min = propSchema["minimum"].asDouble();
        if (value.asDouble() < min) {
          return path + " must be at least " + std::to_string(min);
        }
      }
      if (propSchema.isMember("maximum") && propSchema["maximum"].isNumeric()) {
        double max = propSchema["maximum"].asDouble();
        if (value.asDouble() > max) {
          return path + " must be at most " + std::to_string(max);
        }
      }
    } else if (expectedType == "boolean") {
      if (!value.isBool()) {
        return path + " must be a boolean";
      }
    } else if (expectedType == "array") {
      if (!value.isArray()) {
        return path + " must be an array";
      }
      if (propSchema.isMember("minItems") && propSchema["minItems"].isInt()) {
        int minItems = propSchema["minItems"].asInt();
        if (static_cast<int>(value.size()) < minItems) {
          return path + " must have at least " + std::to_string(minItems) + " items";
        }
      }
      if (propSchema.isMember("maxItems") && propSchema["maxItems"].isInt()) {
        int maxItems = propSchema["maxItems"].asInt();
        if (static_cast<int>(value.size()) > maxItems) {
          return path + " must have at most " + std::to_string(maxItems) + " items";
        }
      }
    } else if (expectedType == "object") {
      if (!value.isObject()) {
        return path + " must be an object";
      }
    }
  }

  return "";
}

std::string ToolValidator::checkRequired(const Json::Value& args, const std::vector<std::string>& required,
                                         const std::string& path) const {
  for (const auto& req : required) {
    if (!args.isMember(req)) {
      return "missing required parameter: " + req;
    }
    // Check that it's not null
    if (args[req].isNull()) {
      return "parameter '" + req + "' cannot be null";
    }
  }
  return "";
}

} // namespace nexus
