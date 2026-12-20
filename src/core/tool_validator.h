#ifndef TOOL_VALIDATOR_H
#define TOOL_VALIDATOR_H

#include "core/json_util.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace nexus {

class ToolValidator {
public:
    ToolValidator();
    ~ToolValidator();

    // Load schemas from tool definitions
    bool loadSchemas(const rapidjson::Value& toolsConfig);

    // Validate arguments against a tool's schema
    // Returns empty string if valid, error message if invalid
    std::string validate(const std::string& toolName,
                         const rapidjson::Value& args) const;

    // Validate arguments against an AD-HOC schema (virtual tools — MCP
    // externals whose parameters never pass through loadSchemas). Same
    // semantics: empty = valid. The parameters shape is the tools.json
    // "parameters" object (JSON-Schema).
    std::string validateWithSchema(const std::string& toolName,
                                   const rapidjson::Value& parameters,
                                   const rapidjson::Value& args) const;

    // Check if validator is available
    bool isAvailable() const;

private:
    bool hasValijson_;
    // We'll use a simple approach without valijson for now
    // The schemas are in tools.json parameters field

    // Both documents OWN their trees (rapidjson::Document is move-only;
    // `properties` is a deep copy rather than a pointer into `schema` so a
    // moved ToolSchema can never dangle).
    struct ToolSchema {
        rapidjson::Document schema;
        std::vector<std::string> required;
        rapidjson::Document properties;
    };

    std::unordered_map<std::string, ToolSchema> schemas_;

    // Build a ToolSchema from a tools.json "parameters" object (the
    // shared extraction behind loadSchemas and validateWithSchema).
    ToolSchema extractSchema(const rapidjson::Value& parameters) const;

    // Core validation over an extracted schema (shared by validate and
    // validateWithSchema).
    std::string validateAgainst(const std::string& toolName,
                                const ToolSchema& schema,
                                const rapidjson::Value& args) const;

    // Helper: validate a value against a schema type
    std::string validateValue(const rapidjson::Value& value,
                              const rapidjson::Value& propSchema,
                              const std::string& path) const;

    // Helper: check required fields
    std::string checkRequired(const rapidjson::Value& args,
                              const std::vector<std::string>& required,
                              const std::string& path) const;
};

} // namespace nexus

#endif // TOOL_VALIDATOR_H
