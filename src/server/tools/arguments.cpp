#include "minimal/tools/arguments.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace minimal::tools {
namespace {

// JSON Schema's "integer" is a number with no fractional part, whatever its
// spelling: 1.0 is one, and a model that writes `"limit": 100.0` is right.
bool IsIntegral(const nlohmann::json& value) {
    if (value.is_number_integer()) return true;
    if (!value.is_number_float()) return false;
    const double number = value.get<double>();
    return std::isfinite(number) && std::trunc(number) == number;
}

// The JSON type a value arrived as, in the schema's vocabulary: an integral
// number is an "integer", any other number a "number".
std::string ReceivedType(const nlohmann::json& value) {
    if (IsIntegral(value)) return "integer";
    if (value.is_number()) return "number";
    return value.type_name();
}

bool HasType(const nlohmann::json& value, std::string_view type) {
    if (type == "string") return value.is_string();
    if (type == "integer") return IsIntegral(value);
    if (type == "number") return value.is_number();
    if (type == "boolean") return value.is_boolean();
    if (type == "array") return value.is_array();
    if (type == "object") return value.is_object();
    if (type == "null") return value.is_null();
    return true;  // a type this checker does not know: not its call to refuse
}

std::string WithArticle(std::string_view type) {
    const bool vowel = !type.empty() && std::string_view("aeiou").find(type.front()) !=
                                            std::string_view::npos;
    return std::string(vowel ? "an " : "a ") + std::string(type);
}

void Append(std::string& out, const std::string& problem) {
    if (!out.empty()) out += "; ";
    out += problem;
}

}  // namespace

std::string CheckArguments(std::string_view tool, const nlohmann::json& schema,
                           const nlohmann::json& input,
                           const std::map<std::string, std::string, std::less<>>& missing_hints) {
    static const nlohmann::json kEmptyObject = nlohmann::json::object();
    // No arguments at all is an empty call, whose missing fields are the
    // useful thing to name -- not a type error.
    if (input.is_null()) return CheckArguments(tool, schema, kEmptyObject, missing_hints);
    if (!input.is_object()) {
        return "the arguments of " + std::string(tool) + " must be a JSON object, got " +
               ReceivedType(input);
    }
    static const nlohmann::json kEmptyArray = nlohmann::json::array();
    const auto properties_it = schema.find("properties");
    const nlohmann::json& properties =
        properties_it != schema.end() && properties_it->is_object() ? *properties_it : kEmptyObject;
    const auto required_it = schema.find("required");
    const nlohmann::json& required =
        required_it != schema.end() && required_it->is_array() ? *required_it : kEmptyArray;

    // The schema's field names, required ones first in the schema's order,
    // each once: a required name is a field even if `properties` leaves it
    // out, so no call is told a field is unknown and then that it is needed.
    std::vector<std::string> required_names;
    for (const auto& name : required) {
        if (!name.is_string()) continue;
        const auto& field = name.get_ref<const std::string&>();
        if (std::find(required_names.begin(), required_names.end(), field) == required_names.end()) {
            required_names.push_back(field);
        }
    }
    std::vector<std::string> optional_names;
    for (const auto& [key, value] : properties.items()) {
        if (std::find(required_names.begin(), required_names.end(), key) == required_names.end()) {
            optional_names.push_back(key);
        }
    }
    const auto declared = [&](const std::string& key) {
        return std::find(required_names.begin(), required_names.end(), key) !=
                   required_names.end() ||
               properties.contains(key);
    };
    // Unknown fields are refused only where the schema closes them, as JSON
    // Schema would: an open schema let the model send them.
    const auto additional = schema.find("additionalProperties");
    const bool closed = additional != schema.end() && *additional == false;

    std::string problems;
    bool shape_wrong = false;  // a field unknown or missing: the field list helps
    if (closed) {
        for (const auto& [key, value] : input.items()) {
            if (!declared(key)) {
                Append(problems, "`" + key + "` is not a field of " + std::string(tool));
                shape_wrong = true;
            }
        }
    }
    for (const auto& field : required_names) {
        if (input.contains(field)) continue;
        std::string problem = "`" + field + "` is missing";
        if (const auto hint = missing_hints.find(field); hint != missing_hints.end()) {
            problem += " (" + hint->second + ")";
        }
        Append(problems, problem);
        shape_wrong = true;
    }
    for (const auto& [key, value] : input.items()) {
        const auto property = properties.find(key);
        if (property == properties.end() || !property->is_object()) continue;
        const auto type = property->find("type");
        if (type == property->end() || !type->is_string()) continue;
        const auto& expected = type->get_ref<const std::string&>();
        if (!HasType(value, expected)) {
            Append(problems, "`" + key + "` must be " + WithArticle(expected) + ", got " +
                                 ReceivedType(value));
        }
    }
    if (problems.empty() || !shape_wrong) return problems;

    // The whole contract, so a model that guessed the fields need not guess
    // again: required ones in the schema's order, then the optional ones.
    const auto join = [](const std::vector<std::string>& names) {
        std::string joined;
        for (const auto& name : names) joined += (joined.empty() ? "" : ", ") + name;
        return joined;
    };
    const std::string tool_name(tool);
    if (required_names.empty() && optional_names.empty()) {
        problems += ". " + tool_name + " takes no fields";
    } else if (required_names.empty()) {
        problems += ". " + tool_name + "'s fields are all optional: " + join(optional_names);
    } else {
        problems += ". " + tool_name + " takes " + join(required_names);
        if (!optional_names.empty()) problems += "; optional: " + join(optional_names);
    }
    return problems;
}

std::string UnknownArguments(std::string_view tool, const nlohmann::json& schema,
                             const nlohmann::json& input) {
    if (!input.is_object()) return {};
    const auto additional = schema.find("additionalProperties");
    if (additional == schema.end() || *additional != false) return {};
    // CheckArguments on just the unknown fields, with the required ones
    // present as placeholders: one wording, the same field list, and no
    // "missing" line -- those are the tool's own to report.
    nlohmann::json probe = nlohmann::json::object();
    bool any_unknown = false;
    const auto properties = schema.find("properties");
    const auto required = schema.find("required");
    for (const auto& [key, value] : input.items()) {
        const bool declared =
            (properties != schema.end() && properties->is_object() && properties->contains(key)) ||
            (required != schema.end() && required->is_array() &&
             std::find(required->begin(), required->end(), key) != required->end());
        if (!declared) {
            probe[key] = value;
            any_unknown = true;
        }
    }
    if (!any_unknown) return {};
    // Types are not this check's either: the placeholders carry no type to
    // refuse.
    nlohmann::json untyped = schema;
    if (untyped.contains("properties") && untyped["properties"].is_object()) {
        for (auto& [name, property] : untyped["properties"].items()) {
            (void)name;
            if (property.is_object()) property.erase("type");
        }
    }
    if (required != schema.end() && required->is_array()) {
        for (const auto& name : *required) {
            if (name.is_string()) probe[name.get<std::string>()] = nullptr;
        }
    }
    return CheckArguments(tool, untyped, probe);
}

std::int64_t IntegerArgument(const nlohmann::json& value) {
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    if (value.is_number_unsigned()) {
        const auto number = value.get<std::uint64_t>();
        return number > static_cast<std::uint64_t>(kMax) ? kMax : static_cast<std::int64_t>(number);
    }
    if (value.is_number_float()) {
        // INT64_MIN is -2^63, exact as a double; INT64_MAX rounds up to 2^63,
        // so both bounds come from the minimum.
        constexpr double kBound = -static_cast<double>(kMin);
        const double number = value.get<double>();
        if (number >= kBound) return kMax;
        if (number <= -kBound) return kMin;
        return static_cast<std::int64_t>(number);
    }
    return value.get<std::int64_t>();
}

}  // namespace minimal::tools
