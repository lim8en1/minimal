#include "host_permission_model.hpp"

#include <algorithm>

#include <cctype>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/tools/pattern_match.hpp"
#include "permission.hpp"
#include "url_policy.hpp"

namespace minimal::tools_web {
namespace {

using tools::PermissionMode;

struct Rule {
    PermissionMode mode;
    bool from_preset;
};

struct HostLayer {
    // glob (lowercased) -> rule, operator's and preset's merged: a preset
    // rule replaces the operator's for the same glob.
    std::map<std::string, Rule> rules;
    std::optional<PermissionMode> default_mode;
    // Untrusted preset: the operator's answer alone, to fold the preset's with.
    bool clamp = false;
    std::map<std::string, Rule> global_rules;
    std::optional<PermissionMode> global_default;
    bool default_from_preset = false;
};

PermissionMode ParseMode(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + " must be \"allow\", \"ask\" or \"deny\"");
}

std::string Lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

void ParseSlice(const nlohmann::json& slice, const char* where, bool from_preset,
                std::map<std::string, Rule>& rules,
                std::optional<PermissionMode>& default_mode) {
    if (slice.is_null()) return;
    if (!slice.is_object()) throw std::runtime_error(std::string(where) + " must be an object");
    for (const auto& [key, value] : slice.items()) {
        if (key == "default") {
            default_mode = ParseMode(value, std::string(where) + ".default");
        } else if (key == "hosts") {
            if (!value.is_object()) {
                throw std::runtime_error(std::string(where) + ".hosts must be {glob: mode}");
            }
            for (const auto& [glob, mode] : value.items()) {
                if (config::IsCommentKey(glob)) continue;  // no host glob starts with "//"
                if (glob.empty()) throw std::runtime_error(std::string(where) + ": empty host glob");
                // Fetches of non-ASCII hosts are refused (url_policy.cpp) in
                // favour of their ASCII `xn--` form, which is what a rule then
                // has to match: a rule spelled in Unicode could never apply.
                for (const char c : glob) {
                    if (!isascii(static_cast<unsigned char>(c))) {
                        throw std::runtime_error(std::string(where) + ".hosts[\"" + glob +
                                                 "\"]: write a non-ASCII host in its ASCII "
                                                 "(xn--) form");
                    }
                }
                // A rule matches the URL's host alone: one with a port, or an
                // IPv6 address in brackets, loaded but never matched. A bare
                // IPv6 address has two colons or more.
                if (glob.find_first_of("[]") != std::string::npos ||
                    std::count(glob.begin(), glob.end(), ':') == 1) {
                    throw std::runtime_error(std::string(where) + ".hosts[\"" + glob +
                                             "\"]: name the host alone (no port, and an IPv6 "
                                             "address without brackets)");
                }
                // A URL's host is judged without its FQDN dot (url_policy.cpp),
                // so a glob ending in one could never match.
                if (glob.back() == '.') {
                    throw std::runtime_error(std::string(where) + ".hosts[\"" + glob +
                                             "\"]: write the host without its trailing dot");
                }
                rules[Lower(glob)] = Rule{
                    ParseMode(mode, std::string(where) + ".hosts[\"" + glob + "\"]"), from_preset};
            }
        } else if (!config::IsCommentKey(key)) {
            // Every config file's comment convention ("//..."); anything else
            // unknown is a typo, and a typo'd rule silently ignored is less
            // protection than written.
            throw std::runtime_error(std::string(where) + ": unknown key '" + key + "'");
        }
    }
}

// Literal characters: what "more specific" means.
std::size_t Specificity(const std::string& glob) {
    std::size_t literal = 0;
    for (const char c : glob) {
        if (c != '*' && c != '?') ++literal;
    }
    return literal;
}

struct Match {
    Rule rule;
    std::string glob;
};

std::optional<Match> BestMatch(const std::map<std::string, Rule>& rules, const std::string& host) {
    std::optional<Match> best;
    std::size_t best_specificity = 0;
    for (const auto& [glob, rule] : rules) {
        if (!tools::GlobMatch(glob, host, /*slash_terminates=*/false)) continue;
        const auto specificity = Specificity(glob);
        if (!best || specificity > best_specificity ||
            (specificity == best_specificity && rule.mode < best->rule.mode)) {
            best = Match{rule, glob};
            best_specificity = specificity;
        }
    }
    return best;
}

struct Answer {
    PermissionMode mode;
    std::string why;        // the operator's: names the preset and the default key
    std::string model_why;  // the model's: the host and what the rule says
    bool from_preset = false;  // a preset's own host rule or default decided
};

Answer Decide(const std::map<std::string, Rule>& rules,
              const std::optional<PermissionMode>& default_mode, bool default_from_preset,
              const std::optional<std::string>& host) {
    const std::string subject = host ? "host `" + *host + "`" : std::string("this call");
    if (host) {
        if (const auto match = BestMatch(rules, *host)) {
            return {match->rule.mode,
                    std::string(match->rule.from_preset ? "preset: " : "") + "host " + *host +
                        " matches `" + match->glob +
                        "`=" + std::string(tools::mode_name(match->rule.mode)),
                    tools::model_rule_text(subject, match->rule.mode), match->rule.from_preset};
        }
    }
    if (default_mode) {
        return {*default_mode,
                std::string(default_from_preset ? "preset: " : "") +
                    "tools-web default=" + std::string(tools::mode_name(*default_mode)),
                tools::model_rule_text(subject, *default_mode), default_from_preset};
    }
    return {kDefaultHostMode,
            "tools-web default=" + std::string(tools::mode_name(kDefaultHostMode)),
            tools::model_rule_text(subject, kDefaultHostMode), false};
}

class HostPermissionModel final : public tools::PermissionModel {
public:
    explicit HostPermissionModel(WebSettings settings) : settings_(std::move(settings)) {}

    // The permission key is the tool's original name, or "tools-web.<name>"
    // when another plugin also provides that name (name resolution).
    bool Claims(std::string_view key) const override {
        return key == "web_fetch" || key == "web_search" || key == "tools-web.web_fetch" ||
               key == "tools-web.web_search";
    }

    tools::PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        HostLayer layer;
        ParseSlice(operator_slice, "plugins.d/tools-web.json: permissions", /*from_preset=*/false,
                   layer.global_rules,
                   layer.global_default);
        std::map<std::string, Rule> preset_rules;
        std::optional<PermissionMode> preset_default;
        ParseSlice(preset_slice, "plugins: tools-web", /*from_preset=*/true,
                   preset_rules, preset_default);
        layer.rules = layer.global_rules;
        for (const auto& [glob, rule] : preset_rules) layer.rules[glob] = rule;
        layer.default_mode = preset_default ? preset_default : layer.global_default;
        layer.default_from_preset = preset_default.has_value();
        layer.clamp = !preset_trusted && (!preset_rules.empty() || preset_default);
        return std::make_shared<const HostLayer>(std::move(layer));
    }

    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        static const HostLayer kEmpty;
        const auto& layer =
            query.layer != nullptr ? *static_cast<const HostLayer*>(query.layer) : kEmpty;
        const auto host = HostFor(query);
        Answer answer = Decide(layer.rules, layer.default_mode, layer.default_from_preset, host);
        if (layer.clamp) {
            // An untrusted preset only narrows the operator's own answer.
            const Answer global = Decide(layer.global_rules, layer.global_default, false, host);
            if (global.mode < answer.mode) answer = global;
        }
        return {answer.mode, answer.why, answer.model_why};
    }

    nlohmann::json DescribeSlice() const override {
        return nlohmann::json{
            {"path", "permissions"},
            {"type", "json"},
            {"default", {{"default", std::string(tools::mode_name(kDefaultHostMode))},
                         {"hosts", nlohmann::json::object()}}},
            {"doc", "Per-host rules for web_fetch and web_search: \"default\" for an unmatched "
                    "host, \"hosts\": {glob: allow|ask|deny}; the most specific glob wins. A "
                    "preset's `plugins:` entry overrides them."},
            {"apply", "restart"}};
    }

    std::string Describe(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& l = *static_cast<const HostLayer*>(layer);
        std::string out = "default=" + std::string(tools::mode_name(l.default_mode.value_or(kDefaultHostMode)));
        for (const auto& [glob, rule] : l.rules) {
            out += " " + glob + "=" + std::string(tools::mode_name(rule.mode));
        }
        return out;
    }

    // The same rules by host glob, without the config's `default` key: an
    // unmatched host is `*`, which every host matches least specifically.
    tools::ModelRules DescribeForModel(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& l = *static_cast<const HostLayer*>(layer);
        // What an unmatched host gets: a `*` rule matches before the default.
        const auto fallback_of = [](const std::map<std::string, Rule>& rules,
                                    const std::optional<PermissionMode>& default_mode) {
            const auto any = rules.find("*");
            return any != rules.end() ? any->second.mode
                                      : default_mode.value_or(kDefaultHostMode);
        };
        // An untrusted preset only narrows (Resolve's clamp): each entry is
        // folded with the operator's answer for the hosts it names -- the
        // operator's BEST match for the glob, as Resolve's Decide picks it,
        // not only an operator rule spelled the same way: a preset
        // `api.example.com` under an operator `*.example.com`=deny is denied
        // at the gate, and the brief must not say otherwise.
        const auto fold = [&](const std::string& glob, PermissionMode mode) {
            if (!l.clamp) return mode;
            return tools::most_restrictive(
                mode, Decide(l.global_rules, l.global_default, false, glob).mode);
        };
        tools::ModelRules out;
        out.scope = "web_fetch and web_search, by host";
        out.entries.push_back({"`*`", fold("*", fallback_of(l.rules, l.default_mode)), {}});
        for (const auto& [glob, rule] : l.rules) {
            if (glob == "*") continue;  // said above
            out.entries.push_back({"`" + glob + "`", fold(glob, rule.mode), {}});
        }
        return out;
    }

private:
    std::optional<std::string> HostFor(const tools::PermissionQuery& query) const {
        const std::string_view key = query.permission_key;
        const bool search = key == "web_search" || key == "tools-web.web_search";
        if (search) {
            if (settings_.search_api_url.empty()) return std::nullopt;
            return HostOf(settings_.search_api_url);
        }
        if (!query.input.is_object() || !query.input.contains("url") ||
            !query.input.at("url").is_string()) {
            return std::nullopt;
        }
        return HostOf(query.input.at("url").get<std::string>());
    }

    WebSettings settings_;
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakeHostPermissionModel(WebSettings settings) {
    return std::make_shared<const HostPermissionModel>(std::move(settings));
}

}  // namespace minimal::tools_web
