#include "minimal/client/sdk/schema_form_model.hpp"

#include <algorithm>
#include <map>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/plugin_config_store.hpp"

namespace minimal::client {

bool SchemaFlag(const nlohmann::json& field, const char* key) {
    const auto it = field.find(key);
    return it != field.end() && it->is_boolean() && it->get<bool>();
}

namespace {

using nlohmann::json;

// A schema field's array key ("choices", "items"): empty when absent or of
// another type.
json ArrayOf(const json& field, const char* key) {
    const auto it = field.find(key);
    return it != field.end() && it->is_array() ? *it : json::array();
}

// A "member" field names one key (or array index) of its config as it is,
// dots included -- a model id "gpt-4.1" is not a group -- rather than a
// dotted path into it.
bool IsMember(const json& field) { return SchemaFlag(field, "member"); }

const json* MemberOf(const json& config, const std::string& key) {
    if (config.is_object()) {
        const auto it = config.find(key);
        return it != config.end() ? &*it : nullptr;
    }
    if (config.is_array()) {
        try {
            const std::size_t index = std::stoul(key);
            return index < config.size() ? &config[index] : nullptr;
        } catch (const std::exception&) {
            return nullptr;
        }
    }
    return nullptr;
}

// "{…} 3 keys" / "[…] 2 items": a nested value's row.
std::string NodeSummary(const json& value) {
    if (value.is_object()) return "{…} " + std::to_string(value.size()) + (value.size() == 1 ? " key" : " keys");
    if (value.is_array()) return "[…] " + std::to_string(value.size()) + (value.size() == 1 ? " item" : " items");
    return value.dump();
}

// The describe's check findings, or null. By reference: a copy per row (and
// per entry row) made a long list's rows quadratic in its findings.
const json& ResultsOf(const json& describe) {
    static const json kNone;
    if (!describe.is_object() || !describe.contains("checks") || !describe.at("checks").is_object()) {
        return kNone;
    }
    const json& checks = describe.at("checks");
    return checks.contains("results") ? checks.at("results") : kNone;
}

// A finding's text member: "" when absent or not a string. value() threw
// type_error on a wrong-typed one, and the throw dropped a whole field (or
// the header) over one malformed finding.
std::string TextOf(const json& result, const char* key) {
    if (!result.is_object()) return {};
    const auto it = result.find(key);
    return it != result.end() && it->is_string() ? it->get<std::string>() : std::string();
}

int Severity(const std::string& level) {
    return level == "error" ? 3 : level == "warning" ? 2 : level == "ok" ? 1 : 0;  // NOLINT(readability-magic-numbers): an order, not quantities
}

// `result` on `row`, when it is worse than what the row already has.
void Worst(FormRow& row, const json& result) {
    const std::string level = TextOf(result, "level");
    if (Severity(level) <= Severity(row.check_level)) return;
    row.check_level = level;
    row.check_message = TextOf(result, "message");
}

// An entry row's check: the worst finding under its prefix.
void EntryCheck(FormRow& row, const json& describe, const std::string& prefix) {
    const json& results = ResultsOf(describe);
    if (!results.is_array()) return;
    for (const auto& result : results) {
        if (!result.is_object()) continue;
        const std::string path = TextOf(result, "path");
        if (path.rfind(prefix, 0) == 0 || path == prefix.substr(0, prefix.size() - 1)) Worst(row, result);
    }
}

FormRow FieldRow(const json& field, const json& describe, const std::string& label) {
    FormRow row;
    row.path = field.value("path", "");
    row.label = field.value("label", label);
    row.type = field.value("type", "json");
    row.doc = field.value("doc", "");
    row.live = field.value("apply", "restart") == "live";
    row.field = field;
    // By reference into `describe`: value() would return a temporary, and the
    // pointer ConfigGet answers with would dangle.
    static const json kNone = json::object();
    const json& config = describe.contains("config") ? describe.at("config") : kNone;
    const json* configured =
        IsMember(field) ? MemberOf(config, row.path) : common::ConfigGet(config, row.path);
    row.overridden = configured != nullptr;
    row.value = configured != nullptr ? *configured : field.value("default", json());
    // Structure reads as its shape ("{…} 3 keys"): its members are a form away.
    const bool structured = row.type == "json_node" ||
                            (row.type == "json" && (row.value.is_object() || row.value.is_array()));
    row.shown = structured ? NodeSummary(row.value) : common::DisplayValue(field, row.value);
    row.holds_secret = common::HoldsMaskedSecret(field, row.value);
    if (row.value.is_string() && row.shown == row.value.dump()) {
        // Plain text, not a JSON literal -- and no raw control character
        // (a newline, an ESC) from a config value or a default on screen.
        row.shown = StripControlChars(row.value.get_ref<const std::string&>());
        if (row.shown.empty()) row.shown = "\"\"";
    }
    if (const auto it = describe.find("pending"); it != describe.end() && it->is_array()) {
        row.pending = std::find(it->begin(), it->end(), row.path) != it->end();
    }
    if (describe.contains("unused") && describe.at("unused").is_object() &&
        describe.at("unused").contains(row.path) &&
        describe.at("unused").at(row.path).is_string()) {
        row.unused = describe.at("unused").at(row.path).get<std::string>();
    }
    if (const json& results = ResultsOf(describe); results.is_array()) {
        for (const auto& result : results) {
            if (!result.is_object() || TextOf(result, "path") != row.path) continue;
            Worst(row, result);
        }
    }
    return row;
}

// One item's line: its set values in schema order, secrets masked.
std::string ItemSummary(const json& items, const json& item) {
    std::string out;
    for (const auto& field : items) {
        if (!field.is_object()) continue;
        const std::string key = field.value("path", "");
        // A dotted item path reads through nested objects, as the item's own
        // form rows read it (FieldRow).
        const json* set = !item.is_object() ? nullptr
                          : IsMember(field) ? MemberOf(item, key)
                                            : common::ConfigGet(item, key);
        const json value = set != nullptr ? *set : field.value("default", json());
        if (value.is_null() || (value.is_string() && value.get<std::string>().empty())) continue;
        std::string shown = common::DisplayValue(field, value);
        if (value.is_string() && shown == value.dump()) {
            shown = StripControlChars(value.get_ref<const std::string&>());
        }
        out += (out.empty() ? "" : "  ") + shown;
    }
    return out.empty() ? "(empty)" : out;
}

// `row`, and for an object map its entry rows (by name) and add row.
void AppendMap(std::vector<FormRow>& rows, FormRow row, const json& describe) {
    const json map = row.value.is_object() ? row.value : json::object();
    const json items = ArrayOf(row.field, "items");
    row.shown = map.empty() ? "(none)" : std::to_string(map.size()) + (map.size() == 1 ? " entry" : " entries");
    const FormRow base = row;
    rows.push_back(std::move(row));
    for (const auto& [name, entry] : map.items()) {
        if (name.rfind("//", 0) == 0) continue;   // a comment key
        FormRow item = base;
        item.item_key = name;
        item.label = name;
        item.shown = ItemSummary(items, entry);
        item.check_level.clear();
        item.check_message.clear();
        EntryCheck(item, describe, base.path + "." + name + ".");
        rows.push_back(std::move(item));
    }
    FormRow add = base;
    add.add_item = true;
    add.label = "+";
    add.shown = "add an entry";
    add.overridden = false;
    // The list's mark is the list row's: on "+" it read as about the new entry.
    add.check_level.clear();
    add.check_message.clear();
    rows.push_back(std::move(add));
}

// `row`, and for an object list its item rows and add row.
void AppendField(std::vector<FormRow>& rows, FormRow row, const json& describe) {
    if (row.type == "object_map") {
        AppendMap(rows, std::move(row), describe);
        return;
    }
    if (row.type != "object_list") {
        rows.push_back(std::move(row));
        return;
    }
    const json list = row.value.is_array() ? row.value : json::array();
    const json items = ArrayOf(row.field, "items");
    row.shown = list.empty() ? "(none)" : std::to_string(list.size()) + (list.size() == 1 ? " entry" : " entries");
    const FormRow base = row;
    rows.push_back(std::move(row));
    for (std::size_t i = 0; i < list.size(); ++i) {
        FormRow item = base;
        item.item = static_cast<int>(i);
        item.label = std::to_string(i + 1);
        item.shown = ItemSummary(items, list[i]);
        item.check_level.clear();
        item.check_message.clear();
        EntryCheck(item, describe, base.path + "[" + std::to_string(i) + "].");
        rows.push_back(std::move(item));
    }
    FormRow add = base;
    add.add_item = true;
    add.label = "+";
    add.shown = "add an entry";
    add.overridden = false;
    // The list's mark is the list row's: on "+" it read as about the new entry.
    add.check_level.clear();
    add.check_message.clear();
    rows.push_back(std::move(add));
}

}  // namespace

std::vector<FormRow> BuildFormRows(const json& describe) {
    std::vector<FormRow> top;
    std::vector<std::string> group_order;
    std::map<std::string, std::vector<FormRow>> groups;
    // A schema that is not an object has no fields: json::value() on it
    // would throw type_error out of the form instead.
    if (!describe.is_object() || !describe.contains("schema") ||
        !describe.at("schema").is_object()) {
        return top;
    }
    const json& schema = describe.at("schema");
    const auto fields = schema.find("fields");
    if (fields == schema.end() || !fields->is_array()) return top;
    for (const auto& field : *fields) {
        // A field of another shape (a key of the wrong type included) is
        // left out on its own: json::value() and get() threw type_error out
        // of the whole form.
        if (!field.is_object()) continue;
        try {
            const std::string path = field.value("path", "");
            const auto dot = IsMember(field) ? std::string::npos : path.find('.');
            if (dot == std::string::npos) {
                std::vector<FormRow> built;
                AppendField(built, FieldRow(field, describe, path), describe);
                for (auto& row : built) top.push_back(std::move(row));
                continue;
            }
            const std::string group = path.substr(0, dot);
            std::vector<FormRow> built;
            AppendField(built, FieldRow(field, describe, path.substr(dot + 1)), describe);
            if (!groups.count(group)) group_order.push_back(group);
            auto& rows = groups[group];
            for (auto& row : built) rows.push_back(std::move(row));
        } catch (const json::exception&) {
            continue;
        }
    }
    std::vector<FormRow> rows = std::move(top);
    for (const auto& group : group_order) {
        FormRow header;
        header.header = true;
        header.label = group;
        rows.push_back(std::move(header));
        for (auto& row : groups[group]) rows.push_back(std::move(row));
    }
    return rows;
}

FormAction ActionFor(const FormRow& row, bool can_pick) {
    if (row.item >= 0 || !row.item_key.empty() || row.add_item) return FormAction::kOpen;
    if (row.type == "json_node") return FormAction::kOpen;
    // A schema-less JSON value with structure opens as an inferred form.
    if (row.type == "json" && (row.value.is_object() || row.value.is_array())) return FormAction::kOpen;
    if (row.type == "boolean") return FormAction::kToggle;
    if (can_pick && (row.type == "enum" || row.field.contains("format"))) return FormAction::kPick;
    if (row.type == "enum") return FormAction::kCycle;
    return FormAction::kEdit;
}

std::string NextValueText(const FormRow& row) {
    if (row.type == "boolean") return row.value == true ? "false" : "true";
    const json choices = ArrayOf(row.field, "choices");
    if (choices.empty()) return row.value.is_string() ? row.value.get<std::string>() : "";
    // A choice of another type reads as its JSON text: get<std::string>()
    // threw out of the key handler.
    const auto text_of = [](const json& choice) {
        return choice.is_string() ? choice.get<std::string>() : choice.dump();
    };
    for (std::size_t i = 0; i < choices.size(); ++i) {
        if (choices[i] == row.value) return text_of(choices[(i + 1) % choices.size()]);
    }
    return text_of(choices[0]);
}

std::string EditText(const FormRow& row) {
    // A structured value holding an item's secret (an object list's or map's
    // own row) would dump the literal key into the editor: the rows mask it,
    // so the editor must too.
    if (SchemaFlag(row.field, "secret") || row.holds_secret) return {};
    // A json field edits as JSON: an unquoted string (or an empty null) was
    // text its own parser then refused, unchanged.
    if (row.type == "json") return row.value.dump();
    if (row.value.is_string()) return row.value.get<std::string>();
    if (row.value.is_null()) return {};
    return row.value.dump();
}

bool SubmitSaves(const FormRow& row, const std::string& text) {
    return !(SchemaFlag(row.field, "secret") && text.empty());
}

int NextFieldRow(const std::vector<FormRow>& rows, int from, int step) {
    for (int i = from + step; i >= 0 && i < static_cast<int>(rows.size()); i += step) {
        if (!rows[i].header) return i;
    }
    return from;
}

json ListOf(const FormRow& row) { return row.value.is_array() ? row.value : json::array(); }

json ChecksUnder(const json& checks, const std::string& prefix) {
    if (!checks.is_object()) return nullptr;
    json out = checks;
    out["results"] = json::array();
    const auto results = checks.find("results");
    if (results == checks.end() || !results->is_array()) return out;
    for (const auto& result : *results) {
        if (!result.is_object()) continue;
        const std::string path = TextOf(result, "path");
        // A finding about the entry itself (its path without the trailing
        // separator, as EntryCheck matches it) is the entry form's own:
        // dropped, it showed on the list's row and vanished inside.
        const bool itself = !prefix.empty() && path == prefix.substr(0, prefix.size() - 1);
        if (!itself && path.rfind(prefix, 0) != 0) continue;
        json relative = result;
        relative["path"] = itself ? std::string() : path.substr(prefix.size());
        out["results"].push_back(std::move(relative));
    }
    return out;
}

std::string CheckSummary(const json& describe) {
    if (!describe.is_object() || !describe.contains("checks") || !describe.at("checks").is_object()) {
        return {};
    }
    const json& checks = describe.at("checks");
    if (TextOf(checks, "state") == "running") return "checking...";
    // A check hook that has not run yet: said, so its `c` has a line to
    // stand under.
    if (TextOf(checks, "state") == "idle") return "checks: not run yet";
    if (TextOf(checks, "state") != "done") return {};
    int errors = 0;
    int warnings = 0;
    // Only objects: a finding of another shape threw out of the header.
    if (const json& results = ResultsOf(describe); results.is_array()) {
        for (const auto& result : results) {
            if (!result.is_object()) continue;
            const std::string level = TextOf(result, "level");
            errors += level == "error" ? 1 : 0;
            warnings += level == "warning" ? 1 : 0;
        }
    }
    if (errors == 0 && warnings == 0) return "checks: all good";
    std::string out = "checks:";
    if (errors > 0) out += " " + std::to_string(errors) + (errors == 1 ? " error" : " errors");
    if (warnings > 0) {
        out += std::string(errors > 0 ? "," : "") + " " + std::to_string(warnings) +
               (warnings == 1 ? " warning" : " warnings");
    }
    return out;
}

std::vector<FormRow> PluginChecks(const json& describe) {
    std::vector<FormRow> out;
    const json& results = ResultsOf(describe);
    if (!results.is_array()) return out;
    for (const auto& result : results) {
        if (!result.is_object() || TextOf(result, "path") != "") continue;
        FormRow row;
        row.check_level = TextOf(result, "level");
        row.check_message = TextOf(result, "message");
        if (!row.check_message.empty()) out.push_back(std::move(row));
    }
    return out;
}

json ItemDraft(const FormRow& row) {
    if (row.type == "object_map") {
        const json map = row.value.is_object() ? row.value : json::object();
        json draft = !row.item_key.empty() && map.contains(row.item_key)
                         ? map.at(row.item_key)
                         : row.field.value("item_template", json::object());
        if (!draft.is_object()) draft = json::object();
        draft[std::string(kMapKeyField)] = row.item_key;
        return draft;
    }
    const json list = ListOf(row);
    if (row.item >= 0 && row.item < static_cast<int>(list.size())) return list[row.item];
    const json sample = row.field.value("item_template", json::object());
    return sample.is_object() ? sample : json::object();
}

json ItemDescribe(const FormRow& list_row, const json& item) {
    json fields = ArrayOf(list_row.field, "items");
    if (list_row.type == "object_map") {
        // The entry's name, first: what the key describes (its doc, format --
        // a model id gets the model chooser), required.
        // Only an object describes it (a key of another type threw below).
        const auto given = list_row.field.find("key");
        json key = given != list_row.field.end() && given->is_object() ? *given : json::object();
        key["path"] = kMapKeyField;
        key["label"] = "name";
        key["type"] = "string";
        key["required"] = true;
        key["member"] = true;
        fields.insert(fields.begin(), std::move(key));
    }
    return {{"schema", {{"fields", std::move(fields)}}},
            {"config", item.is_object() ? item : json::object()}};
}

json InferredDescribe(const json& value) {
    json fields = json::array();
    const auto field_for = [](const std::string& path, const json& member, std::string label) {
        std::string type = "string";
        if (member.is_boolean()) type = "boolean";
        else if (member.is_number_integer()) type = "integer";
        else if (member.is_number()) type = "number";
        else if (member.is_object() || member.is_array()) type = "json_node";
        else if (member.is_null()) type = "json";
        return json{{"path", path}, {"label", std::move(label)}, {"type", type}, {"member", true}};
    };
    if (value.is_object()) {
        for (const auto& [key, member] : value.items()) fields.push_back(field_for(key, member, key));
    } else if (value.is_array()) {
        for (std::size_t i = 0; i < value.size(); ++i) {
            fields.push_back(field_for(std::to_string(i), value[i], "[" + std::to_string(i) + "]"));
        }
    }
    return {{"schema", {{"fields", std::move(fields)}}}, {"config", value}};
}

json* MemberSlot(json& draft, const FormRow& row) {
    if (draft.is_array()) {
        try {
            const std::size_t index = std::stoul(row.path);
            return index < draft.size() ? &draft[index] : nullptr;
        } catch (const std::exception&) {
            return nullptr;
        }
    }
    if (!draft.is_object()) draft = json::object();
    return &draft[row.path];
}

bool SetNode(json& parent, const FormRow& row, json value, std::string& error) {
    if (!IsMember(row.field)) {
        // A value in the way of the path (a string where an object goes, in
        // a hand-edited file): said, not thrown out of the key handler.
        // On a copy: ConfigSet may have made intermediate objects when it
        // throws, and a refused write leaves the draft as it was.
        json updated = parent;
        try {
            common::ConfigSet(updated, row.path, std::move(value));
        } catch (const std::exception& failure) {
            error = failure.what();
            return false;
        }
        parent = std::move(updated);
        return true;
    }
    json* slot = MemberSlot(parent, row);
    if (slot == nullptr) {
        error = row.path + ": no such item";   // as SetItemField says it
        return false;
    }
    *slot = std::move(value);
    return true;
}

bool SetItemField(json& item, const FormRow& row, const std::string& text, std::string& error) {
    try {
        json value = common::ParseFieldValue(row.field, text);
        if (IsMember(row.field)) {
            json* slot = MemberSlot(item, row);
            if (slot == nullptr) throw std::invalid_argument(row.path + ": no such item");
            *slot = std::move(value);
        } else {
            common::ConfigSet(item, row.path, std::move(value));
        }
        return true;
    } catch (const std::exception& failure) {
        error = failure.what();
        return false;
    }
}

void UnsetItemField(json& item, const FormRow& row) {
    if (!IsMember(row.field)) {
        common::ConfigUnset(item, row.path);
        return;
    }
    if (item.is_object()) {
        item.erase(row.path);
    } else if (item.is_array()) {
        try {
            const std::size_t index = std::stoul(row.path);
            if (index < item.size()) item.erase(item.begin() + static_cast<long>(index));
        } catch (const std::exception&) {
        }
    }
}

bool MapWithEntry(json& map, const std::string& old_key, json draft, std::string& error) {
    // Nothing written until the name is good; a draft of another shape is
    // refused, not thrown on.
    if (!draft.is_object()) {
        error = "the entry is not an object";
        return false;
    }
    const auto named = draft.find(std::string(kMapKeyField));
    const std::string key = named != draft.end() && named->is_string() ? named->get<std::string>()
                                                                       : std::string();
    draft.erase(std::string(kMapKeyField));
    if (key.empty()) {
        error = "give the entry a name";
        return false;
    }
    // Every config reader skips a "//" key as a comment: the entry would
    // vanish on the next read.
    if (key.rfind("//", 0) == 0) {
        error = "a name cannot start with //";
        return false;
    }
    if (key != old_key && map.contains(key)) {
        error = "\"" + key + "\" already has an entry";
        return false;
    }
    if (!map.is_object()) map = json::object();
    if (!old_key.empty() && key != old_key) map.erase(old_key);
    map[key] = std::move(draft);
    return true;
}

json MapWithout(const json& map, const std::string& key) {
    json out = map.is_object() ? map : json::object();
    out.erase(key);
    return out;
}

json ParseLooseValue(const std::string& text) {
    json parsed = json::parse(text, nullptr, /*allow_exceptions=*/false);
    return parsed.is_discarded() ? json(text) : parsed;
}

json ListWithItem(const json& list, int index, const json& item) {
    json out = list.is_array() ? list : json::array();
    if (index >= 0 && index < static_cast<int>(out.size())) {
        out[index] = item;
    } else {
        out.push_back(item);
    }
    return out;
}

json ListWithout(const json& list, int index) {
    json out = list.is_array() ? list : json::array();
    if (index >= 0 && index < static_cast<int>(out.size())) out.erase(out.begin() + index);
    return out;
}

json ListMoved(const json& list, int index, int step) {
    json out = list.is_array() ? list : json::array();
    const int size = static_cast<int>(out.size());
    if (index < 0 || index >= size) return out;
    const int to = std::clamp(index + step, 0, size - 1);
    if (to == index) return out;
    json moved = out[index];
    out.erase(out.begin() + index);
    out.insert(out.begin() + to, std::move(moved));
    return out;
}

}  // namespace minimal::client
