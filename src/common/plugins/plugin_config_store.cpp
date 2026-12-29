#include "minimal/common/plugin_config_store.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <system_error>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/json_config_loader.hpp"

namespace minimal::common {
namespace {

using nlohmann::json;

std::vector<std::string> Split(std::string_view path) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t dot = path.find('.', start);
        parts.emplace_back(path.substr(start, dot == std::string_view::npos ? path.npos : dot - start));
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return parts;
}

std::string Quote(std::string_view text) { return "\"" + std::string(text) + "\""; }

}  // namespace

const json* ConfigGet(const json& config, std::string_view path) {
    const json* node = &config;
    for (const auto& part : Split(path)) {
        if (!node->is_object()) return nullptr;
        const auto it = node->find(part);
        if (it == node->end()) return nullptr;
        node = &*it;
    }
    return node;
}

void ConfigSet(json& config, std::string_view path, json value) {
    // Checked here rather than left to operator[], whose type_error is not
    // the std::invalid_argument the header promises.
    if (!config.is_object() && !config.is_null()) {
        throw std::invalid_argument("the config holds a value, not an object");
    }
    const auto parts = Split(path);
    json* node = &config;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        json& next = (*node)[parts[i]];
        if (next.is_null()) next = json::object();
        if (!next.is_object()) {
            throw std::invalid_argument(Quote(parts[i]) + " holds a value, not an object");
        }
        node = &next;
    }
    (*node)[parts.back()] = std::move(value);
}

bool ConfigUnset(json& config, std::string_view path) {
    const auto parts = Split(path);
    // The chain of objects down to the leaf's parent, to prune on the way up.
    std::vector<json*> chain{&config};
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        json* node = chain.back();
        if (!node->is_object() || !node->contains(parts[i])) return false;
        chain.push_back(&(*node)[parts[i]]);
    }
    if (!chain.back()->is_object() || chain.back()->erase(parts.back()) == 0) return false;
    for (std::size_t i = chain.size() - 1; i > 0; --i) {
        if (!chain[i]->empty()) break;
        chain[i - 1]->erase(parts[i - 1]);
    }
    return true;
}

namespace {

// The schema's field list, or null when it has none. A schema comes from a
// plugin's describe hook: one that is malformed ("fields" not a list, an
// entry not an object) must read as "no such field", not throw json's
// type_error out of the CLI and the config endpoint.
const json* SchemaFields(const json& schema) {
    if (!schema.is_object()) return nullptr;
    const auto it = schema.find("fields");
    return it != schema.end() && it->is_array() ? &*it : nullptr;
}

}  // namespace

const json* SchemaField(const json& schema, std::string_view path) {
    const json* fields = SchemaFields(schema);
    if (fields == nullptr) return nullptr;
    for (const auto& field : *fields) {
        if (field.is_object() && field.value("path", "") == path) return &field;
    }
    return nullptr;
}

json ParseFieldValue(const json& field, std::string_view text) {
    const std::string type = field.value("type", "json");
    const std::string path = field.value("path", "");
    const auto fail = [&](const std::string& message) -> json {
        throw std::invalid_argument(path + ": " + message);
    };
    if (type == "string") return std::string(text);
    if (type == "enum") {
        std::string list;
        for (const auto& choice : field.value("choices", json::array())) {
            if (choice == text) return std::string(text);
            list += (list.empty() ? "" : ", ") + choice.dump();
        }
        return fail("must be one of " + list + ", got " + Quote(text));
    }
    if (type == "boolean") {
        if (text == "true") return true;
        if (text == "false") return false;
        return fail("must be true or false, got " + Quote(text));
    }
    if (type == "integer") {
        std::size_t used = 0;
        long long value = 0;
        try {
            value = std::stoll(std::string(text), &used);
        } catch (const std::exception&) {
            used = 0;
        }
        if (used == 0 || used != text.size()) return fail("must be an integer, got " + Quote(text));
        if (field.contains("minimum") && value < field.at("minimum").get<long long>()) {
            return fail("must be at least " + field.at("minimum").dump() + ", got " + Quote(text));
        }
        if (field.contains("maximum") && value > field.at("maximum").get<long long>()) {
            return fail("must be at most " + field.at("maximum").dump() + ", got " + Quote(text));
        }
        return value;
    }
    if (type == "number") {
        std::size_t used = 0;
        double value = 0;
        try {
            value = std::stod(std::string(text), &used);
        } catch (const std::exception&) {
            used = 0;
        }
        if (used == 0 || used != text.size() || !std::isfinite(value)) {
            return fail("must be a number, got " + Quote(text));
        }
        // One-sided, as for integers: a field with only a maximum read
        // "must be between null and 1.0".
        if (field.contains("minimum") && value < field.at("minimum").get<double>()) {
            return fail("must be at least " + field.at("minimum").dump() + ", got " + Quote(text));
        }
        if (field.contains("maximum") && value > field.at("maximum").get<double>()) {
            return fail("must be at most " + field.at("maximum").dump() + ", got " + Quote(text));
        }
        return value;
    }
    // string_list, string_map, json: the text is JSON.
    const json parsed = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded()) return fail("must be JSON, got " + Quote(text));
    const auto all_strings = [](const json& node) {
        for (const auto& element : node) {
            if (!element.is_string()) return false;
        }
        return true;
    };
    if (type == "string_list" && !(parsed.is_array() && all_strings(parsed))) {
        return fail("must be a JSON list of strings");
    }
    if (type == "string_map" && !(parsed.is_object() && all_strings(parsed))) {
        return fail("must be a JSON object of strings");
    }
    // What Reader::MaybeStringMap refuses on the next load, refused now: a
    // value saved from here must not fail the plugin's own parse later.
    if (type == "string_map") {
        const auto crlf = [](const std::string& text) {
            return text.find_first_of("\r\n") != std::string::npos;
        };
        for (const auto& [name, element] : parsed.items()) {
            if (config::IsCommentKey(name)) continue;
            if (crlf(name) || crlf(element.get<std::string>())) {
                return fail("must not contain a CR or LF, in " + Quote(name));
            }
        }
    }
    // Every element an object, as Reader::ObjectList/ObjectMap require (a
    // map's comment keys aside, which the reader skips).
    if (type == "object_list") {
        const bool objects = parsed.is_array() &&
                             std::all_of(parsed.begin(), parsed.end(),
                                         [](const json& element) { return element.is_object(); });
        if (!objects) return fail("must be a JSON list of objects");
    }
    if (type == "object_map") {
        if (!parsed.is_object()) return fail("must be a JSON object of entries");
        for (const auto& [name, element] : parsed.items()) {
            if (!config::IsCommentKey(name) && !element.is_object()) {
                return fail("must be a JSON object of entries");
            }
        }
    }
    return parsed;
}

std::optional<std::string> UnusedReason(const json& schema, const json& field,
                                        const json& config) {
    if (!field.is_object() || !field.contains("when") || !field.at("when").is_object()) {
        return std::nullopt;
    }
    const json& when = field.at("when");
    const std::string on = when.value("field", "");
    const json* condition_field = SchemaField(schema, on);
    const json* configured = ConfigGet(config, on);
    const json value = configured != nullptr ? *configured
                       : condition_field != nullptr ? condition_field->value("default", json())
                                                    : json();
    if (when.value("set", false)) {
        const bool set = !(value.is_null() || (value.is_string() && value.get<std::string>().empty()));
        if (set) return std::nullopt;
        return on + " is not set";
    }
    for (const auto& allowed : when.value("in", json::array())) {
        if (allowed == value) return std::nullopt;
    }
    return on + " is " + (value.is_string() ? value.get<std::string>() : value.dump());
}

std::vector<EffectiveField> EffectiveConfig(const json& schema, const json& config) {
    std::vector<EffectiveField> out;
    const json* fields = SchemaFields(schema);
    if (fields == nullptr) return out;
    for (const auto& field : *fields) {
        if (!field.is_object()) continue;
        EffectiveField row;
        row.path = field.value("path", "");
        row.field = &field;
        if (const json* value = ConfigGet(config, row.path)) {
            row.value = *value;
            row.overridden = true;
        } else {
            row.value = field.value("default", json());
        }
        row.unused = UnusedReason(schema, field, config);
        out.push_back(std::move(row));
    }
    return out;
}

namespace {

// `value` without its comment keys, at any depth: every reader skips them,
// so a comment edited inside a field's value changes nothing.
json WithoutComments(const json& value) {
    if (value.is_object()) {
        json out = json::object();
        for (const auto& [key, item] : value.items()) {
            if (!config::IsCommentKey(key)) out[key] = WithoutComments(item);
        }
        return out;
    }
    if (value.is_array()) {
        json out = json::array();
        for (const auto& item : value) out.push_back(WithoutComments(item));
        return out;
    }
    return value;
}

}  // namespace

ConfigChange DiffConfig(const json& schema, const json& before, const json& after) {
    ConfigChange change;
    const auto old_rows = EffectiveConfig(schema, before);
    const auto new_rows = EffectiveConfig(schema, after);
    for (std::size_t i = 0; i < old_rows.size(); ++i) {
        if (old_rows[i].value == new_rows[i].value) continue;
        if (WithoutComments(old_rows[i].value) == WithoutComments(new_rows[i].value)) continue;
        if (old_rows[i].unused && new_rows[i].unused) {
            change.unused.push_back(old_rows[i].path);
            continue;
        }
        change.paths.push_back(old_rows[i].path);
        if (old_rows[i].field->value("apply", "restart") != "live") change.all_live = false;
    }
    // A key the schema does not list (only possible in a hand-edited file):
    // the plugin will refuse it anyway, and nothing about it is live.
    // flatten() of {} is one entry under the empty pointer, not none.
    const auto flat = [](const json& config) {
        return config.is_object() && !config.empty() ? config.flatten() : json::object();
    };
    const json flat_before = flat(before);
    const json flat_after = flat(after);
    std::set<std::string> pointers;
    for (const auto& [pointer, value] : flat_before.items()) pointers.insert(pointer);
    for (const auto& [pointer, value] : flat_after.items()) pointers.insert(pointer);
    for (const auto& pointer : pointers) {
        if (pointer.empty()) continue;
        // Pointer to dotted path: a separator becomes '.', and a segment's
        // escapes are decoded ("~1" is a '/' in the key, "~0" a '~') -- left
        // as-is, a key "a/b" was reported as "a~1b".
        // A comment key anywhere on the way is a comment, not a change.
        std::string path;
        std::string segment;
        bool comment = false;
        for (std::size_t i = 1; i <= pointer.size(); ++i) {
            if (i == pointer.size() || pointer[i] == '/') {
                comment = comment || config::IsCommentKey(segment);
                path += segment;
                if (i < pointer.size()) path += '.';
                segment.clear();
            } else if (pointer[i] == '~' && i + 1 < pointer.size()) {
                segment += pointer[++i] == '1' ? '/' : '~';
            } else {
                segment += pointer[i];
            }
        }
        if (comment) continue;
        // Inside a schema field (a "json" field's subtree): compared above.
        bool known = false;
        for (std::string prefix = path;; prefix = prefix.substr(0, prefix.rfind('.'))) {
            if (SchemaField(schema, prefix) != nullptr) known = true;
            if (known || prefix.find('.') == std::string::npos) break;
        }
        if (known) continue;
        // Presence as well as value: an unknown key set to null is still a
        // key the plugin will refuse.
        const auto in_before = flat_before.find(pointer);
        const auto in_after = flat_after.find(pointer);
        if (in_before != flat_before.end() && in_after != flat_after.end() &&
            *in_before == *in_after) {
            continue;
        }
        change.paths.push_back(path);
        change.all_live = false;
    }
    return change;
}

json MaskSecrets(const json& field, const json& value) {
    if (field.value("secret", false) && value.is_string()) {
        const std::string text = value.get<std::string>();
        const bool reference =
            text.empty() || text.rfind("secret:", 0) == 0 || text.rfind("env:", 0) == 0;
        return reference ? value : json("****");
    }
    if (!field.contains("items") || !field.at("items").is_array()) return value;
    // A list's or a map's items: each item field masked in place, at its
    // path inside the item.
    const auto mask_item = [&field](json item) {
        if (!item.is_object()) return item;
        for (const auto& item_field : field.at("items")) {
            const std::string path = item_field.value("path", "");
            if (const json* inner = ConfigGet(item, path)) {
                ConfigSet(item, path, MaskSecrets(item_field, *inner));
            }
        }
        return item;
    };
    json out = value;
    if (out.is_array()) {
        for (auto& item : out) item = mask_item(item);
    } else if (out.is_object()) {
        for (auto& [name, item] : out.items()) item = mask_item(item);
    }
    return out;
}

bool HoldsMaskedSecret(const json& field, const json& value) {
    return MaskSecrets(field, value) != value;
}

std::string DisplayValue(const json& field, const json& value) {
    return value.is_null() ? "(unset)" : MaskSecrets(field, value).dump();
}

json ReadPluginConfigFile(const std::filesystem::path& path, const std::string& label) {
    json loaded = config::LoadJsonConfig<json>(
        path, label, config::AbsencePolicy::kDefaultOnMissing,
        config::EmptyFilePolicy::kTreatAsAbsent, [&](const json& doc) {
            if (!doc.is_object()) throw config::ConfigError(label + ": must be a JSON object");
            return doc;
        });
    return loaded.is_object() ? loaded : json::object();
}

std::string WritePluginConfigFile(const std::filesystem::path& path, const json& config,
                                  EmptyConfig empty) {
    std::error_code ec;
    if (config.empty() && empty == EmptyConfig::kRemoveFile) {
        std::filesystem::remove(path, ec);
        return ec ? "could not remove " + path.string() + ": " + ec.message() : "";
    }
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return "could not create " + path.parent_path().string() + ": " + ec.message();
    // Owner-only: a secret field may hold a literal key (only a "secret:"/
    // "env:" reference is safe to share). write_file gives that to a new file
    // and keeps an existing file's mode -- so a hand-made 0644 file would
    // carry the key this write puts in it to every local user. Narrow it
    // first, before the key is in it; owner bits are left as they were. The
    // path itself, never a symlink's target: the write replaces a link with
    // a new owner-only file, and chmod through it narrowed a file this write
    // never touches.
    constexpr auto kNotOwner = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
    if (const auto status = std::filesystem::symlink_status(path, ec);
        !ec && std::filesystem::is_regular_file(status) &&
        (status.permissions() & kNotOwner) != std::filesystem::perms::none) {
        std::filesystem::permissions(path, kNotOwner, std::filesystem::perm_options::remove, ec);
        if (ec) return "could not make " + path.string() + " owner-only: " + ec.message();
    }
    const WriteOutcome outcome =
        write_file(path, config.dump(2) + "\n",
                   std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    return outcome.ok ? "" : "could not write " + path.string() + ": " + outcome.error;
}

}  // namespace minimal::common
