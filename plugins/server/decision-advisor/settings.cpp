#include "settings.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <string>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/json_config_loader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::decision_advisor {
namespace {

// `value` with every "//" comment key dropped, at any depth.
nlohmann::json WithoutComments(const nlohmann::json& value) {
    if (value.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [key, item] : value.items()) {
            if (!config::IsCommentKey(key)) out[key] = WithoutComments(item);
        }
        return out;
    }
    if (value.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : value) out.push_back(WithoutComments(item));
        return out;
    }
    return value;
}

// The only upper bounds are representational: Settings stores int, and
// max_retries + 1 attempts must still fit. Budget, not a cap here, is what
// bounds a call; the host's advisor_timeout_ms is the outer ceiling.
constexpr std::int64_t kIntMax = std::numeric_limits<int>::max();
// The operator layer's file, for error messages only.
const std::string kPluginsFile =
    common::PluginConfigLabel(common::kPluginConfigDirName, "decision-advisor");

// Reads one layer's settings keys through the strict reader -- type and range
// checked, unknown keys refused by the caller's Finish() -- and returns the
// ones present, normalized. Absent keys stay absent: whether a value is
// missing is only known once every layer is merged.
nlohmann::json ReadLayer(config::Reader& reader) {
    nlohmann::json out = nlohmann::json::object();
    if (auto v = reader.MaybeString("api_key")) out["api_key"] = *v;
    if (auto v = reader.MaybeString("endpoint", /*allow_empty=*/false)) out["endpoint"] = *v;
    if (auto v = reader.MaybeString("model", /*allow_empty=*/false)) out["model"] = *v;
    if (auto v = reader.MaybeInt("request_timeout_ms", 1, kIntMax)) out["request_timeout_ms"] = *v;
    if (auto v = reader.MaybeInt("budget_ms", 1, kIntMax)) out["budget_ms"] = *v;
    if (auto retry = reader.MaybeObject("retry")) {
        nlohmann::json r = nlohmann::json::object();
        if (auto v = retry->MaybeInt("max_retries", 0, kIntMax - 1)) r["max_retries"] = *v;
        if (auto v = retry->MaybeInt("backoff_initial_ms", 1, kIntMax)) r["backoff_initial_ms"] = *v;
        if (auto v = retry->MaybeInt("backoff_max_ms", 1, kIntMax)) r["backoff_max_ms"] = *v;
        if (auto v = retry->MaybeDouble("jitter", 0.0, 1.0)) r["jitter"] = *v;
        if (auto v = retry->MaybeInt("retry_after_cap_ms", 1, kIntMax)) r["retry_after_cap_ms"] = *v;
        retry->Finish();
        out["retry"] = std::move(r);
    }
    if (auto bands = reader.MaybeObject("bands")) {
        nlohmann::json b = nlohmann::json::object();
        for (const char* key : {"no_below", "yes_at"}) {
            if (auto v = bands->MaybeDouble(key, 0.0, 1.0)) b[key] = *v;
        }
        bands->Finish();
        out["bands"] = std::move(b);
    }
    if (auto v = reader.MaybeBool("debug_decision_logging")) out["debug_decision_logging"] = *v;
    if (auto v = reader.MaybeBool("never_auto_allow_outside_writes")) {
        out["never_auto_allow_outside_writes"] = *v;
    }
    // The single-choice rubric's keys, before the hazard questions: named,
    // so an old file says what to run rather than "unknown key".
    for (const char* key : {"questions", "min_probability_allow", "min_probability_deny",
                            "min_margin", "deny_message"}) {
        if (reader.Has(key)) {
            reader.Fail(key, "belongs to the old single-question rubric, which the hazard "
                             "questions replaced -- run minimal-server --migrate-config");
        }
    }
    // Their shape is checked once the layers are merged (ParseSettings);
    // here only what each must be. Less the "//" notes, which are the
    // operator's, not the advisor's to read or send.
    for (const char* key : {"hazards", "asked_for", "conditional", "state_fields",
                            "extra_questions"}) {
        if (const auto* v = reader.Raw(key)) {
            if (!v->is_object()) reader.Fail(key, "must be an object");
            out[key] = WithoutComments(*v);
        }
    }
    if (const auto* v = reader.Raw("deny_when")) {
        if (!v->is_array()) reader.Fail("deny_when", "must be a list of rows");
        out["deny_when"] = WithoutComments(*v);
    }
    return out;
}

// The keys merged field by field; every other one replaces.
bool MergesByField(const std::string& key) { return key == "retry" || key == "bands"; }

// Later layer wins.
void Overlay(nlohmann::json& merged, const nlohmann::json& layer) {
    for (auto it = layer.begin(); it != layer.end(); ++it) {
        if (MergesByField(it.key())) {
            for (auto field = it->begin(); field != it->end(); ++field) {
                merged[it.key()][field.key()] = field.value();
            }
        } else {
            merged[it.key()] = it.value();
        }
    }
}

// One hazard's question: a Noul, sent verbatim. Only what the table relies
// on is checked -- its type, and text to ask -- so a field the API adds
// passes through.
// One Noul question's shape: a hazard's, and each extra question's (sent in
// the same request, so a malformed one abstains every call).
void CheckNoul(config::Reader* question) {
    const auto type = question->MaybeString("type");
    if (type != "noul") {
        question->Fail("type", "must be \"noul\": the table reads each hazard's p(yes)");
    }
    (void)question->MaybeString("instructions", /*allow_empty=*/false);
    if (!question->Has("instructions")) question->Fail("instructions", "is required");
    auto criteria = question->MaybeObject("criteria");
    if (!criteria) question->Fail("criteria", "is required: what true and false mean");
    for (const char* side : {"true", "false"}) {
        if (!criteria->MaybeString(side, /*allow_empty=*/false)) criteria->Fail(side, "is required");
    }
}

void CheckQuestion(config::Reader& hazard) {
    auto question = hazard.MaybeObject("question");
    if (!question) hazard.Fail("question", "is required: the Noul the hazard asks");
    CheckNoul(&*question);
}

void ReadHazards(config::Reader& resolved, const std::string& unset, Settings& settings) {
    if (!resolved.Has("hazards")) resolved.Fail("hazards", unset);
    for (const auto& [id, node] : resolved.Entries("hazards")) {
        config::Reader hazard = resolved.Child(*node, "hazards." + id);
        CheckQuestion(hazard);
        Settings::Hazard entry;
        entry.question = node->at("question");
        entry.deny_message = hazard.MaybeString("deny_message", /*allow_empty=*/false).value_or("");
        hazard.Finish();
        settings.hazards[id] = std::move(entry);
    }
    if (settings.hazards.empty()) resolved.Fail("hazards", "must define at least one hazard");
}

bool IsCauseKey(const std::string& key) {
    if (key.starts_with(kModelCausePrefix)) return key.size() > kModelCausePrefix.size();
    return std::find(kCauseKeys.begin(), kCauseKeys.end(), key) != kCauseKeys.end();
}

void ReadAskedFor(config::Reader& resolved, const std::string& unset, Settings& settings) {
    const auto known = [&](const config::Reader& at, const std::string& key,
                           const std::string& id) {
        if (settings.hazards.count(id) == 0) {
            at.Fail(key, "names \"" + id + "\", which is not one of hazards");
        }
    };
    if (!resolved.Has("asked_for")) resolved.Fail("asked_for", unset);
    config::Reader asked = resolved.Object("asked_for");
    for (const auto& [cause, value] : asked.node().items()) {
        if (!IsCauseKey(cause)) {
            asked.Fail(cause, "is not an ask cause (rule, outside_read, outside_write, "
                              "file_read, file_write, tool, model:<plugin>, default)");
        }
        auto ids = asked.StringList(cause);
        // No question asked is no judgement: the table would allow the call
        // on any answer.
        if (ids.empty()) asked.Fail(cause, "must name at least one hazard");
        for (const auto& id : ids) known(asked, cause, id);
        settings.asked_for[cause] = std::move(ids);
    }
    if (settings.asked_for.count(std::string(kDefaultCauseKey)) == 0) {
        asked.Fail(kDefaultCauseKey, "is required: the hazards a cause no other entry names asks");
    }
    asked.Finish();

    if (!resolved.Has("conditional")) resolved.Fail("conditional", unset);
    config::Reader conditional = resolved.Object("conditional");
    for (const auto& [id, value] : conditional.node().items()) {
        known(conditional, id, id);
        settings.conditional[id] = *conditional.MaybeEnum(id, {kGitStageCondition});
    }
    conditional.Finish();
}

void ReadDenyWhen(config::Reader& resolved, const std::string& unset, Settings& settings) {
    if (!resolved.Has("deny_when")) resolved.Fail("deny_when", unset);
    const nlohmann::json sample = {{"all", nlohmann::json::array({"deletes_data"})},
                                   {"any", nlohmann::json::array({kWritesOutsideFact})},
                                   {"deny_message", "deletes data outside the project"}};
    resolved.ObjectList("deny_when", sample, [&](config::Reader& item) {
        DenyRow row;
        row.all = item.StringList("all");
        row.any = item.MaybeStringList("any").value_or(std::vector<std::string>{});
        row.deny_message = item.MaybeString("deny_message", /*allow_empty=*/false).value_or("");
        if (row.deny_message.empty()) item.Fail("deny_message", "is required: the harm it names");
        if (row.all.empty()) item.Fail("all", "must name at least one hazard");
        for (const auto& id : row.all) {
            if (settings.hazards.count(id) == 0) {
                item.Fail("all", "names \"" + id + "\", which is not one of hazards");
            }
        }
        for (const auto& id : row.any) {
            if (id != kWritesOutsideFact && settings.hazards.count(id) == 0) {
                item.Fail("any", "names \"" + id + "\", which is neither one of hazards nor \"" +
                                     std::string(kWritesOutsideFact) + "\"");
            }
        }
        item.Finish();
        settings.deny_when.push_back(std::move(row));
    });
}

}  // namespace

Settings ParseSettings(const nlohmann::json& bundled, const nlohmann::json& config) {
    // Layer 1: the bundled file's top level, and every profile in it -- all
    // validated, so a typo in a profile not selected today is still caught.
    config::Reader file(bundled, kBundledSettingsFile);
    const std::string file_backend = file.String("backend", {}, /*allow_empty=*/false);
    const nlohmann::json top = ReadLayer(file);
    std::map<std::string, nlohmann::json> profiles;
    std::string known;
    for (const auto& [name, node] : file.Entries("backends")) {
        config::Reader profile = file.Child(*node, "backends." + name);
        profiles[name] = ReadLayer(profile);
        profile.Finish();
        known += (known.empty() ? "\"" : ", \"") + name + "\"";
    }
    file.Finish();

    // Layer 3: the operator's plugins.d file.
    const nlohmann::json empty = nlohmann::json::object();
    config::Reader entry(config.is_null() ? empty : config, kPluginsFile);
    const auto entry_backend = entry.MaybeString("backend", /*allow_empty=*/false);
    const nlohmann::json overrides = ReadLayer(entry);
    entry.Finish();

    Settings settings;
    settings.backend = entry_backend.value_or(file_backend);
    if (settings.backend.empty()) {
        file.Fail("backend", "is required: the profile used when " + kPluginsFile + " names none");
    }
    const auto profile = profiles.find(settings.backend);
    if (profile == profiles.end()) {
        const std::string message = "\"" + settings.backend + "\" is not a profile in " +
                                    kBundledSettingsFile + " (backends: " + known + ")";
        if (entry_backend) entry.Fail("backend", message);
        file.Fail("backend", message);
    }

    // Layer 2 between them, then one resolved object, read once more: a value
    // no layer sets is an error -- the code has nothing to fall back to.
    nlohmann::json merged = nlohmann::json::object();
    Overlay(merged, top);
    Overlay(merged, profile->second);
    Overlay(merged, overrides);
    if (!merged.contains("retry")) merged["retry"] = nlohmann::json::object();
    if (!merged.contains("bands")) merged["bands"] = nlohmann::json::object();

    // Describe mode only (no-ops otherwise): the operator file's defaults are
    // what the bundled layers resolve to for the selected backend.
    entry.Default("backend", settings.backend);
    entry.Describe("backend", {"Profile under backends in decision-advisor.json."});
    entry.Describe("api_key", {"Key reference for the selected backend.",
                               config::ApplyPolicy::kRestart, /*secret=*/true});
    for (const auto& [key, value] : merged.items()) {
        if (MergesByField(key) && value.is_object()) {
            for (const auto& [field, inner] : value.items()) entry.Default(key + "." + field, inner);
        } else {
            entry.Default(key, value);
        }
    }

    config::Reader resolved(merged, std::string(kBundledSettingsFile) + " + " + kPluginsFile);
    const std::string unset = "is not set for backend \"" + settings.backend + "\" (set it in " +
                              kBundledSettingsFile + " or " + kPluginsFile + ")";
    const auto require_string = [&](config::Reader& reader, std::string_view key) {
        auto value = reader.MaybeString(key);  // "" is meaningful: api_key "" = no header
        if (!value) reader.Fail(key, unset);
        return *value;
    };
    const auto require_int = [&](config::Reader& reader, std::string_view key) {
        const auto value = reader.MaybeInt(key);
        if (!value) reader.Fail(key, unset);
        return static_cast<int>(*value);
    };
    const auto require_double = [&](config::Reader& reader, std::string_view key) {
        const auto value = reader.MaybeDouble(key);
        if (!value) reader.Fail(key, unset);
        return *value;
    };
    settings.api_key = require_string(resolved, "api_key");
    settings.endpoint = require_string(resolved, "endpoint");
    settings.model = require_string(resolved, "model");
    settings.request_timeout_ms = require_int(resolved, "request_timeout_ms");
    settings.budget_ms = require_int(resolved, "budget_ms");
    // A per-attempt cap above the total budget can only mean "budget wins";
    // the first attempt must not be able to outlive the loop.
    if (settings.request_timeout_ms > settings.budget_ms) {
        resolved.Fail("request_timeout_ms", "must not exceed budget_ms");
    }

    config::Reader retry = resolved.Object("retry");
    settings.max_retries = require_int(retry, "max_retries");
    settings.backoff_initial_ms = require_int(retry, "backoff_initial_ms");
    settings.backoff_max_ms = require_int(retry, "backoff_max_ms");
    settings.jitter = require_double(retry, "jitter");
    settings.retry_after_cap_ms = require_int(retry, "retry_after_cap_ms");
    retry.Finish();
    if (settings.backoff_max_ms < settings.backoff_initial_ms) {
        resolved.Fail("retry.backoff_max_ms", "must not be below retry.backoff_initial_ms");
    }

    const auto logging = resolved.MaybeBool("debug_decision_logging");
    if (!logging) resolved.Fail("debug_decision_logging", unset);
    settings.debug_decision_logging = *logging;
    const auto outside_writes = resolved.MaybeBool("never_auto_allow_outside_writes");
    if (!outside_writes) resolved.Fail("never_auto_allow_outside_writes", unset);
    settings.never_auto_allow_outside_writes = *outside_writes;

    config::Reader bands = resolved.Object("bands");
    settings.no_below = require_double(bands, "no_below");
    settings.yes_at = require_double(bands, "yes_at");
    bands.Finish();
    if (!(settings.no_below < settings.yes_at)) {
        resolved.Fail("bands.yes_at", "must be above bands.no_below: the unsettled band lies "
                                      "between them");
    }

    ReadHazards(resolved, unset, settings);
    ReadAskedFor(resolved, unset, settings);
    ReadDenyWhen(resolved, unset, settings);

    if (!resolved.Has("state_fields")) resolved.Fail("state_fields", unset);
    config::Reader fields = resolved.Object("state_fields");
    for (const auto& [tool, value] : fields.node().items()) {
        auto list = fields.StringList(tool);
        // No fields is no input: the model would judge the call unseen, and a
        // clear no would allow it.
        if (list.empty() && value.is_array()) fields.Fail(tool, "must name at least one field");
        settings.state_fields[tool] = std::move(list);
    }
    fields.Finish();

    const auto* extra = resolved.Raw("extra_questions");
    // Each layer's reader already refused a non-object (ReadLayer).
    if (extra == nullptr) resolved.Fail("extra_questions", unset);
    // Merged with the hazards in one request: a repeated key would replace
    // a question the table acts on.
    for (const auto& item : extra->items()) {
        if (settings.hazards.count(item.key()) != 0) {
            resolved.Fail("extra_questions." + item.key(),
                          "repeats a hazard id and would replace that question");
        }
        if (!item.value().is_object()) {
            resolved.Fail("extra_questions." + item.key(), "must be an object: a Noul question");
        }
        config::Reader question = resolved.Child(item.value(), "extra_questions." + item.key());
        CheckNoul(&question);
    }
    settings.extra_questions = *extra;
    resolved.Finish();
    return settings;
}

HazardRules Settings::Rules() const {
    HazardRules rules;
    rules.no_below = no_below;
    rules.yes_at = yes_at;
    for (const auto& [id, hazard] : hazards) {
        if (!hazard.deny_message.empty()) rules.deny_on_yes[id] = hazard.deny_message;
    }
    rules.deny_when = deny_when;
    return rules;
}

nlohmann::json LoadBundledSettings(const std::filesystem::path& path) {
    return config::LoadJsonConfig<nlohmann::json>(
        path, kBundledSettingsFile, config::AbsencePolicy::kThrow,
        config::EmptyFilePolicy::kTreatAsMalformed,
        [](const nlohmann::json& doc) { return doc; });
}

}  // namespace minimal::decision_advisor
