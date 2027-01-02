// The SDK's JSON Schema module (minimal/common/json_schema.hpp): compile,
// validate, the violation report, the cache bound and the strict-mode check.
// Moved from the node plugin, its first consumer.

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>

#include "minimal/common/json_schema.hpp"

using namespace minimal;

namespace {

nlohmann::json OutputSchema() {
    return nlohmann::json::parse(R"({
        "type": "object",
        "required": ["total", "currency"],
        "additionalProperties": false,
        "properties": {
            "total": {"type": "number"},
            "currency": {"type": "string", "enum": ["EUR", "USD"]}
        }
    })");
}

nlohmann::json InputSchema() {
    return nlohmann::json::parse(R"({
        "type": "object",
        "required": ["text"],
        "properties": {"text": {"type": "string"}}
    })");
}

}  // namespace

TEST_CASE("json_schema: schemas compile once and report every violation with its path",
          "[json_schema]") {
    common::SchemaCache schemas;
    const auto compiled = schemas.Get(OutputSchema());
    CHECK(schemas.Get(OutputSchema()) == compiled);

    CHECK(compiled->Validate(nlohmann::json{{"total", 12.5}, {"currency", "EUR"}}).empty());
    const auto violations =
        compiled->Validate(nlohmann::json{{"total", "12"}, {"currency", "GBP"}, {"x", 1}});
    CHECK(violations.size() >= 2);
    const std::string text = common::FormatViolations(violations);
    CHECK(text.find("/total") != std::string::npos);
    CHECK(text.find("/currency") != std::string::npos);
}

TEST_CASE("json_schema: an invalid schema does not compile", "[json_schema]") {
    common::SchemaCache schemas;
    CHECK_THROWS_AS(schemas.Get(nlohmann::json{{"type", "no-such-type"}}), std::invalid_argument);
    CHECK_THROWS_AS(schemas.Get(nlohmann::json{{"$ref", "https://example.com/s.json"}}),
                    std::invalid_argument);
}

TEST_CASE("json_schema: strict compatibility needs every object closed and fully required",
          "[json_schema]") {
    CHECK(common::IsStrictCompatible(OutputSchema()));
    CHECK_FALSE(common::IsStrictCompatible(InputSchema()));  // additionalProperties open

    auto partial = OutputSchema();
    partial["required"] = nlohmann::json::array({"total"});
    CHECK_FALSE(common::IsStrictCompatible(partial));

    auto nested = OutputSchema();
    nested["properties"]["lines"] = nlohmann::json::parse(
        R"({"type": "array", "items": {"type": "object", "properties": {"a": {"type": "string"}}}})");
    nested["required"].push_back("lines");
    CHECK_FALSE(common::IsStrictCompatible(nested));
    nested["properties"]["lines"]["items"]["required"] = nlohmann::json::array({"a"});
    nested["properties"]["lines"]["items"]["additionalProperties"] = false;
    CHECK(common::IsStrictCompatible(nested));
    // A keyword the check does not walk is not known to be strict-safe.
    for (const char* keyword : {"not", "if", "patternProperties", "contains", "additionalItems",
                                "prefixItems", "unevaluatedProperties", "unevaluatedItems"}) {
        CAPTURE(keyword);
        auto unwalked = nested;
        unwalked["properties"]["lines"][keyword] = nlohmann::json::object();
        CHECK_FALSE(common::IsStrictCompatible(unwalked));
    }
    // An open map -- an additionalProperties subschema, no type or
    // properties beside it -- is an object node, and not closed.
    auto open_map = nested;
    open_map["properties"]["lines"]["items"]["properties"]["a"] =
        nlohmann::json::parse(R"({"additionalProperties": {"type": "string"}})");
    CHECK_FALSE(common::IsStrictCompatible(open_map));
    // The schema is the tool's parameters: only a closed object root is one
    // strict mode takes.
    CHECK_FALSE(common::IsStrictCompatible(nlohmann::json::object()));
    CHECK_FALSE(common::IsStrictCompatible(nlohmann::json{{"type", "string"}}));
    CHECK_FALSE(common::IsStrictCompatible(true));
    // oneOf/allOf are outside strict mode's subset at any depth; anyOf is in.
    for (const char* combinator : {"oneOf", "allOf"}) {
        CAPTURE(combinator);
        auto combined = nested;
        combined["properties"]["lines"]["items"]["properties"]["a"] =
            nlohmann::json{{combinator, nlohmann::json::array({{{"type", "string"}}})}};
        CHECK_FALSE(common::IsStrictCompatible(combined));
    }
    auto any_of = nested;
    any_of["properties"]["lines"]["items"]["properties"]["a"] = nlohmann::json::parse(
        R"({"anyOf": [{"type": "string"}, {"type": "null"}]})");
    CHECK(common::IsStrictCompatible(any_of));
    // A boolean subschema constrains nothing.
    auto boolean = nested;
    boolean["properties"]["lines"]["items"]["properties"]["a"] = true;
    CHECK_FALSE(common::IsStrictCompatible(boolean));
    // Nor does an empty one, or one with only a description.
    for (const auto& shapeless :
         {nlohmann::json::object(), nlohmann::json{{"description", "anything"}}}) {
        auto open = nested;
        open["properties"]["lines"]["items"]["properties"]["a"] = shapeless;
        CHECK_FALSE(common::IsStrictCompatible(open));
    }
    // An array shaped by its items alone is a shape.
    auto items_only = nested;
    items_only["properties"]["lines"]["items"]["properties"]["a"] =
        nlohmann::json{{"items", {{"type", "string"}}}};
    CHECK(common::IsStrictCompatible(items_only));
}

TEST_CASE("json_schema: the schema cache stays bounded and still answers", "[json_schema]") {
    common::SchemaCache schemas;
    for (std::size_t i = 0; i <= common::kMaxCachedSchemas; ++i) {
        schemas.Get(nlohmann::json{{"type", "object"}, {"title", std::to_string(i)}});
    }
    CHECK(schemas.size() <= common::kMaxCachedSchemas);
    CHECK(schemas.Get(OutputSchema())->Validate(nlohmann::json::object()).size() > 0);
}
