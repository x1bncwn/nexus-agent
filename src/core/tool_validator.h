#ifndef TOOL_VALIDATOR_H
#define TOOL_VALIDATOR_H

#include <json/json.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>

namespace nexus {

class ToolValidator {
public:
    ToolValidator();
    ~ToolValidator();

    // Load schemas from tool definitions
    bool loadSchemas(const Json::Value& toolsConfig);

    // Validate arguments against a tool's schema
    // Returns empty string if valid, error message if invalid
    std::string validate(const std::string& toolName, const Json::Value& args) const;

    // Validate arguments against an AD-HOC schema (virtual tools — MCP
    // externals whose parameters never pass through loadSchemas). Same
    // semantics: empty = valid. The parameters shape is the tools.json
    // "parameters" object (JSON-Schema).
    std::string validateWithSchema(const std::string& toolName,
                                   const Json::Value& parameters,
                                   const Json::Value& args) const;

    // Check if validator is available
    bool isAvailable() const;

private:
    bool hasValijson_;
    // We'll use a simple approach without valijson for now
    // The schemas are in tools.json parameters field

    struct ToolSchema {
        Json::Value schema;
        std::vector<std::string> required;
        Json::Value properties;
    };

    std::unordered_map<std::string, ToolSchema> schemas_;

    // Build a ToolSchema from a tools.json "parameters" object (the
    // shared extraction behind loadSchemas and validateWithSchema).
    ToolSchema extractSchema(const Json::Value& parameters) const;

    // Core validation over an extracted schema (shared by validate and
    // validateWithSchema).
    std::string validateAgainst(const std::string& toolName,
                                const ToolSchema& schema,
                                const Json::Value& args) const;

    // Helper: validate a value against a schema type
    std::string validateValue(const Json::Value& value, const Json::Value& propSchema, const std::string& path) const;

    // Helper: check required fields
    std::string checkRequired(const Json::Value& args, const std::vector<std::string>& required, const std::string& path) const;
};

} // namespace nexus

#endif // TOOL_VALIDATOR_H