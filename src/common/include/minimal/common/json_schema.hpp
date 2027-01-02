#pragma once

// JSON Schema (draft-7) for plugins: compile a schema once, validate values
// against it, and tell whether providers' strict tool mode can take it as a
// tool's parameters. An SDK header. Wraps pboettch/json-schema-validator,
// which stays behind the forward declaration below: a plugin including this
// needs nlohmann::json alone.
//
// Consumers: the node plugin's input/output contracts, the compaction-
// structured plugin's record_summary schema.

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/json_schema_policy.hpp"

namespace nlohmann::json_schema {
class json_validator;
}

namespace minimal::common {

// One violation: where in the instance (a JSON pointer, "" = the root) and why.
struct Violation {
    std::string path;
    std::string message;
};

class CompiledSchema {
public:
    // Throws std::invalid_argument with the validator's own message for a
    // schema that is not a valid draft-7 schema (checked against the
    // meta-schema first, so a typo like `type: strng` is refused rather than
    // compiled to a schema that accepts anything), or that $refs anything
    // outside itself -- schemas are self-contained, nothing is fetched.
    explicit CompiledSchema(const nlohmann::json& schema);
    ~CompiledSchema();
    CompiledSchema(const CompiledSchema&) = delete;
    CompiledSchema& operator=(const CompiledSchema&) = delete;

    // Every violation of `instance` (empty = valid). Thread-safe.
    std::vector<Violation> Validate(const nlohmann::json& instance) const;

private:
    std::unique_ptr<nlohmann::json_schema::json_validator> validator_;
};

// Compiled schemas keyed by the schema's canonical dump, so the same schema
// in two places compiles once, and an edited one simply gets a new entry.
class SchemaCache {
public:
    // Compiles on first use; throws what CompiledSchema throws. At most
    // kMaxCachedSchemas stay compiled; past that the cache starts over.
    std::shared_ptr<const CompiledSchema> Get(const nlohmann::json& schema);

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return compiled_.size();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<const CompiledSchema>> compiled_;
};

// "path: message" lines, at most `max_lines` of them plus a count of the rest.
std::string FormatViolations(const std::vector<Violation>& violations,
                             std::size_t max_lines = kMaxReportedViolations);

// True when providers' strict tool mode accepts `schema` as-is as a tool's
// parameters: the root a closed object (type "object", no anyOf/oneOf), every object
// declares additionalProperties: false and requires every property it
// declares, at every level (properties, items, anyOf, $defs,
// definitions), and uses no keyword the check does not walk (not, if/then/
// else, dependentSchemas, dependencies, patternProperties, propertyNames,
// contains, additionalItems, prefixItems, unevaluatedProperties,
// unevaluatedItems, oneOf and allOf), and every node has a shape: a type,
// anyOf, $ref, enum, const, items, properties or additionalProperties
// (`{}` and `true` accept anything). A node with additionalProperties is an object node
// whatever its type says. A schema that is not strict-compatible can still be
// enforced -- by validating what the model sent (CompiledSchema) -- just not
// by constrained decoding.
bool IsStrictCompatible(const nlohmann::json& schema);

}  // namespace minimal::common
