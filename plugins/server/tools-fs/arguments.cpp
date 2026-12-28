#include "arguments.hpp"

#include <algorithm>
#include <vector>

namespace minimal::tools_fs {
namespace {

// The JSON type a value arrived as, in the schema's vocabulary: an integral
// number is an "integer", any other number a "number".
std::string ReceivedType(const nlohmann::json& value) {
    if (value.is_number_integer()) return "integer";
    if (value.is_number()) return "number";
    return value.type_name();
}

bool HasType(const nlohmann::json& value, std::string_view type) {
    if (type == "string") return value.is_string();
    if (type == "integer") return value.is_number_integer();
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

    std::string problems;
    bool shape_wrong = false;  // a field unknown or missing: the field list helps
    for (const auto& [key, value] : input.items()) {
        if (!properties.contains(key)) {
            Append(problems, "`" + key + "` is not a field of " + std::string(tool));
            shape_wrong = true;
        }
    }
    std::vector<std::string> required_names;
    for (const auto& name : required) {
        if (!name.is_string()) continue;
        const auto& field = name.get_ref<const std::string&>();
        required_names.push_back(field);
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
    std::string fields;
    for (const auto& name : required_names) fields += (fields.empty() ? "" : ", ") + name;
    std::string optional;
    for (const auto& [key, value] : properties.items()) {
        if (std::find(required_names.begin(), required_names.end(), key) != required_names.end()) {
            continue;
        }
        optional += (optional.empty() ? "" : ", ") + key;
    }
    if (fields.empty() && optional.empty()) return problems + ". " + std::string(tool) +
                                                   " takes no fields";
    problems += ". " + std::string(tool) + " takes " + (fields.empty() ? optional : fields);
    if (!fields.empty() && !optional.empty()) problems += "; optional: " + optional;
    return problems;
}

}  // namespace minimal::tools_fs
