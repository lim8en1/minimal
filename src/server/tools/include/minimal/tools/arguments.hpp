#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace minimal::tools {

// A call's arguments checked against the tool's own input_schema, before the
// tool reads any of them: fields the schema does not declare, required ones
// the call left out, and declared ones of the wrong JSON type -- every
// problem at once, in one message the model can act on ("`view_range` is not
// a field of edit; `new_str` is missing (use "" to delete)"). The schema is
// the contract the model was shown, so checking against it keeps the error
// and the description from drifting apart. Unknown fields are refused only
// under `additionalProperties: false`, and "integer" is JSON Schema's: 1.0
// is one. Top-level fields only.
//
// `missing_hints` adds a field's own remedy to its "missing" line (new_str:
// `use "" to delete`). Empty result: the call fits the schema.
std::string CheckArguments(std::string_view tool, const nlohmann::json& schema,
                           const nlohmann::json& input,
                           const std::map<std::string, std::string, std::less<>>& missing_hints = {});

// Only the fields a closed schema (`additionalProperties: false`) does not
// declare, named, with the tool's field list -- what ToolExecutor refuses
// for every tool before anything else sees the call: a silently ignored
// field (a removed name, a misspelling) is the model believing it asked for
// something it did not get. Empty: none, or the schema is open. The tool
// keeps its own checks of required fields and types (CheckArguments).
std::string UnknownArguments(std::string_view tool, const nlohmann::json& schema,
                             const nlohmann::json& input);

// The value of a field CheckArguments accepted as an integer, saturated to
// int64: an unsigned past INT64_MAX, or an integral float past either end,
// reads as that end -- so the caller's range check refuses or clamps it, and
// never sees a wrapped value or a float-to-int overflow.
std::int64_t IntegerArgument(const nlohmann::json& value);

}  // namespace minimal::tools
