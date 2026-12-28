#pragma once

#include <map>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace minimal::tools_fs {

// A call's arguments checked against the tool's own input_schema, before the
// tool reads any of them: fields the schema does not declare, required ones
// the call left out, and declared ones of the wrong JSON type -- every
// problem at once, in one message the model can act on ("`view_range` is not
// a field of edit; `new_str` is missing (use "" to delete)"). The schema is
// the contract the model was shown, so checking against it keeps the error
// and the description from drifting apart. Top-level fields only: no fs
// tool takes a nested one.
//
// `missing_hints` adds a field's own remedy to its "missing" line (new_str:
// `use "" to delete`). Empty result: the call fits the schema.
std::string CheckArguments(std::string_view tool, const nlohmann::json& schema,
                           const nlohmann::json& input,
                           const std::map<std::string, std::string, std::less<>>& missing_hints = {});

}  // namespace minimal::tools_fs
