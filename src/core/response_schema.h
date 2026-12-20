#ifndef NEXUS_RESPONSE_SCHEMA_H
#define NEXUS_RESPONSE_SCHEMA_H

#include "core/json_util.h"

#include <string>

#include "core/logger.hpp"

// Valijson for JSON Schema validation of model responses.
#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/rapidjson_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace nexus {

/// The response-format gate: true when the reply is valid according to the
/// response_format schema AND passes the structural checks (a non-empty
/// messages array, non-empty message strings).
///
/// Without valijson (HAVE_VALIJSON undefined) the structural check alone
/// decides.
///
/// `responseFormat` is the full response_format object from the request (the
/// value of LlamaClient::responseFormat_ — the json_schema block from
/// schemas/default.json). A null value means "no schema": the structural
/// check alone decides.
inline bool validateResponseAgainstSchema(
    const std::string& content, const rapidjson::Value& responseFormat) {
  // Structural check: the NATIVE assistant message (assistant_reply.h) —
  // an object with a string `content` and a `tool_calls` array, valid iff
  // the content is non-blank OR there is at least one call. The old private
  // envelope ({"messages":[…],…}) is NOT this shape and fails here.
  auto structuralCheck = [](const std::string& s) -> bool {
    if (s.empty()) return false;
    rapidjson::Document v;
    if (!parseJson(s, v)) return false;
    if (!v.IsObject() || !v.HasMember("content") || !v["content"].IsString() ||
        !v.HasMember("tool_calls") || !v["tool_calls"].IsArray()) {
      return false;
    }
    const bool hasToolCalls = !v["tool_calls"].Empty();
    const std::string content(v["content"].GetString(),
                              v["content"].GetStringLength());
    const bool hasContent =
        content.find_first_not_of(" \t\r\n") != std::string::npos;
    // A tool-only turn carries "content":""; a prose-only turn carries
    // "tool_calls":[]. Both-empty is degenerate and rejected here.
    return hasContent || hasToolCalls;
  };

#ifdef HAVE_VALIJSON
  // Extract the JSON Schema from response_format.json_schema.schema
  if (!responseFormat.IsNull() && responseFormat.IsObject() &&
      responseFormat.HasMember("json_schema") &&
      responseFormat["json_schema"].IsObject() &&
      responseFormat["json_schema"].HasMember("schema")) {
    const rapidjson::Value& schemaValue =
        responseFormat["json_schema"]["schema"];
    if (schemaValue.IsObject()) {
      try {
        // Parse the content as JSON
        rapidjson::Document contentValue;
        if (!parseJson(content, contentValue)) {
          return false;  // Not valid JSON
        }

        // Convert to valijson schema
        valijson::Schema valijsonSchema;
        valijson::SchemaParser parser;
        valijson::adapters::RapidJsonAdapter schemaAdapter(schemaValue);
        parser.populateSchema(schemaAdapter, valijsonSchema);

        // Validate content against schema
        valijson::adapters::RapidJsonAdapter contentAdapter(contentValue);
        valijson::ValidationResults results;
        valijson::Validator validator;
        if (!validator.validate(valijsonSchema, contentAdapter, &results)) {
          // Schema validation failed - log details for debugging
          std::string errMsg = "Schema validation failed: ";
          for (const auto& err : results) {
            errMsg += err.description + "; ";
          }
          Logger::log("[llm-schema-validation] " + errMsg, Logger::DEBUG, "llama_client");
          return false;
        }
        // Schema validation passed - NOW run structural check to ensure
        // non-blank content or a non-empty tool_calls array (the
        // JSON Schema in schemas/default.json allows empty arrays/strings).
        return structuralCheck(content);
      } catch (const std::exception& e) {
        Logger::log("[llm-schema-validation] Valijson exception: " + std::string(e.what()), Logger::WARN, "llama_client");
        // Valijson exception: run structural check explicitly
        return structuralCheck(content);
      }
    }
  }
  // No valijson schema available: run structural check explicitly
  return structuralCheck(content);
#else
  // HAVE_VALIJSON not defined: structural check only
  return structuralCheck(content);
#endif
}

}  // namespace nexus

#endif  // NEXUS_RESPONSE_SCHEMA_H
