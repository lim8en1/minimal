#include "minimal/mcp/mcp_permission_model.hpp"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/common/signal_frame.hpp"
#include "minimal/mcp/naming.hpp"

namespace minimal::mcp {

using tools::PermissionMode;
using tools::rule_text;

namespace {

PermissionMode ParseMode(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + " must be \"allow\", \"ask\" or \"deny\"");
}

bool IsComment(std::string_view key) { return key.rfind("//", 0) == 0; }

std::unordered_map<std::string, PermissionMode> ParseModeMap(const nlohmann::json& value,
                                                             const std::string& where) {
    std::unordered_map<std::string, PermissionMode> out;
    if (value.is_null()) return out;
    if (!value.is_object()) throw std::runtime_error(where + " must be a map of {name: mode}");
    for (const auto& [name, mode] : value.items()) {
        if (IsComment(name)) continue;  // "//" notes, as in every config
        out[name] = ParseMode(mode, where + " '" + name + "'");
    }
    return out;
}

// Every key of `slice` must be one of `known` -- a typo'd rule silently
// ignored is less protection than written.
void RequireKnownKeys(const nlohmann::json& slice, std::initializer_list<std::string_view> known,
                      const std::string& where) {
    if (slice.is_null()) return;
    if (!slice.is_object()) throw std::runtime_error(where + " must be an object");
    for (const auto& [key, value] : slice.items()) {
        (void)value;
        if (IsComment(key)) continue;
        if (std::find(known.begin(), known.end(), key) == known.end()) {
            throw std::runtime_error(where + ": unknown key '" + key + "'");
        }
    }
}

const nlohmann::json& Member(const nlohmann::json& slice, const char* key) {
    static const nlohmann::json kNull;
    return slice.is_object() && slice.contains(key) ? slice.at(key) : kNull;
}

class McpPermissionModel final : public tools::PermissionModel {
public:
    McpPermissionModel(McpLocalityFn locality_of, McpChannelFn is_channel)
        : locality_of_(std::move(locality_of)), is_channel_(std::move(is_channel)) {}

    bool Claims(std::string_view permission_key) const override {
        return !McpServerOf(permission_key).empty();
    }

    tools::PermissionLayer BuildLayer(const nlohmann::json& global_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        RequireKnownKeys(global_slice, {"default", "transport", "tools", "signals"},
                         "plugins.d/mcp.json: permissions");
        RequireKnownKeys(preset_slice, {"servers", "tools", "signals"}, "plugins: mcp");
        PermissionMode global_default = kDefaultServerMode;
        if (global_slice.is_object() && global_slice.contains("default")) {
            global_default = ParseMode(global_slice.at("default"), "mcp default");
        }
        std::unordered_map<std::string, PermissionMode> per_server;
        if (preset_slice.is_object() && preset_slice.contains("servers")) {
            const auto& servers = preset_slice.at("servers");
            if (!servers.is_object()) {
                throw std::runtime_error("mcp servers must be a map of {server: mode}");
            }
            for (const auto& [server, mode] : servers.items()) {
                if (IsComment(server)) continue;
                per_server[server] = ParseMode(mode, "mcp server '" + server + "'");
            }
        }
        McpPermissionPolicy policy = BuildMcpPolicy(per_server, global_default, preset_trusted);
        for (const auto& [transport, mode] :
             ParseModeMap(Member(global_slice, "transport"), "mcp transport")) {
            if (transport != "local" && transport != "remote") {
                throw std::runtime_error("mcp transport keys are \"local\" and \"remote\"");
            }
            policy.per_transport[transport] = mode;
        }
        policy.preset_trusted = preset_trusted;
        policy.operator_tools = ParseModeMap(Member(global_slice, "tools"), "mcp tools");
        policy.preset_tools = ParseModeMap(Member(preset_slice, "tools"), "mcp tools");
        policy.signals = ParseModeMap(Member(global_slice, "signals"), "mcp signals");
        auto preset_signals = ParseModeMap(Member(preset_slice, "signals"), "mcp signals");
        if (preset_trusted) {
            for (auto& [key, mode] : preset_signals) policy.signals[key] = mode;
        } else {
            // Not folded here key by key: the operator's rule that governs a
            // signal may sit under another key (`*` against the preset's
            // `ci/build.completed`), so only the resolved answers compare.
            policy.preset_signals = std::move(preset_signals);
        }
        return std::make_shared<const McpPermissionPolicy>(std::move(policy));
    }

    tools::PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        static const McpPermissionPolicy kDefault;
        const auto& policy = query.layer != nullptr
                                 ? *static_cast<const McpPermissionPolicy*>(query.layer)
                                 : kDefault;
        const std::string server = McpServerOf(query.permission_key);
        const std::optional<std::string> locality =
            locality_of_ ? locality_of_(server) : std::nullopt;
        const std::optional<std::string_view> locality_view =
            locality ? std::optional<std::string_view>(*locality) : std::nullopt;
        tools::PermissionReason why;
        const PermissionMode mode =
            ResolveMcpToolMode(policy, server, query.permission_key, &why, locality_view);
        return tools::PermissionAnswer{mode, std::move(why.text), std::move(why.model)};
    }

    // A rule naming a server or channel that is not configured, or a tool or
    // signal key of no valid shape, governs nothing: resolution never meets
    // it, so the startup check names it. Tools are discovered at runtime, so
    // only their server is checked. Malformed slices are BuildLayer's to
    // reject.
    std::vector<std::string> LintSlices(const nlohmann::json& operator_slice,
                                        const nlohmann::json& preset_slice) const override {
        std::vector<std::string> out;
        // A tool server: the locality lookup answers for channels too, and a
        // channel registers no tools.
        const auto known = [this](const std::string& server) {
            if (is_channel_ && is_channel_(server)) return false;
            return !locality_of_ || locality_of_(server).has_value();
        };
        const auto lint_tools = [&](const nlohmann::json& slice) {
            const nlohmann::json& tools = Member(slice, "tools");
            if (!tools.is_object()) return;
            for (const auto& [key, mode] : tools.items()) {
                (void)mode;
                if (IsComment(key)) continue;
                const std::string server = McpServerOf(key);
                // The tool part must be a name the manager would register:
                // "mcp__fs__", "mcp__fs__a__b" or a non-ASCII one names none.
                const std::string_view tool =
                    server.empty() ? std::string_view()
                                   : std::string_view(key).substr(kMcpPrefix.size() +
                                                                  server.size() +
                                                                  kMcpSeparator.size());
                if (server.empty() || !IsValidMcpToolName(tool) || !IsProviderSafeToolName(key)) {
                    out.push_back("tool rule '" + key +
                                  "' is not an MCP tool name (mcp__<server>__<tool>)");
                } else if (!known(server)) {
                    out.push_back("tool rule '" + key + "' names server '" + server +
                                  "', which is not configured");
                }
            }
        };
        // The grammar signal_mode reads: `*`, `<channel>` or
        // `<channel>/<signal>`, each name in the router's charset. Anything
        // else (`ci/*`, `a/b/c`, `CI`) is a key no signal ever matches.
        // The channel must be a channels.json channel: a tool server's name,
        // or a channel skipped for colliding with one, governs no signal.
        const auto lint_signals = [&](const nlohmann::json& slice) {
            const nlohmann::json& signals = Member(slice, "signals");
            if (!signals.is_object()) return;
            for (const auto& [key, mode] : signals.items()) {
                (void)mode;
                if (IsComment(key) || key == "*") continue;
                const auto slash = key.find('/');
                const std::string channel = key.substr(0, slash);
                if (!common::IsValidSignalName(channel) ||
                    (slash != std::string::npos &&
                     !common::IsValidSignalName(std::string_view(key).substr(slash + 1)))) {
                    out.push_back("signal rule '" + key +
                                  "' is not <channel>/<signal>, <channel> or *");
                } else if (is_channel_ && !is_channel_(channel)) {
                    out.push_back("signal rule '" + key + "' names '" + channel +
                                  "', which is not a configured channel");
                }
            }
        };
        if (preset_slice.is_null()) {
            lint_tools(operator_slice);
            lint_signals(operator_slice);
            return out;
        }
        lint_tools(preset_slice);
        lint_signals(preset_slice);
        const nlohmann::json& servers = Member(preset_slice, "servers");
        if (servers.is_object()) {
            for (const auto& [server, mode] : servers.items()) {
                (void)mode;
                if (!IsComment(server) && !known(server)) {
                    out.push_back("server '" + server + "' is not configured");
                }
            }
        }
        return out;
    }

    nlohmann::json DescribeSlice() const override {
        return nlohmann::json{
            {"path", "permissions"},
            {"type", "json"},
            {"default", {{"default", std::string(tools::mode_name(kDefaultServerMode))}}},
            {"doc", "MCP tools: \"default\" for a server no rule names, \"transport\": "
                    "{local|remote: mode}, \"tools\": {mcp__<server>__<tool>: mode}, "
                    "\"signals\": {<channel>/<signal>|<channel>|*: mode}. A preset's "
                    "`plugins:` entry sets \"servers\", \"tools\" and \"signals\"."},
            {"apply", "restart"}};
    }

    std::optional<tools::PermissionAnswer> ResolveSubject(
        const tools::SubjectQuery& query) const override {
        if (query.subject.kind != "signal" || query.layer == nullptr) return std::nullopt;
        const auto& policy = *static_cast<const McpPermissionPolicy*>(query.layer);
        const std::string& key = query.subject.key;
        const auto slash = key.find('/');
        const std::string channel = key.substr(0, slash);
        const std::string signal = slash == std::string::npos ? std::string() : key.substr(slash + 1);
        const auto mode = policy.signal_mode(channel, signal);
        if (!mode) return std::nullopt;
        return tools::PermissionAnswer{
            *mode, "mcp signal " + key + "=" + std::string(tools::mode_name(*mode)),
            tools::model_rule_text("the `" + key + "` signal", *mode)};
    }

    // What each rule resolves to, folded as Resolve folds it: an untrusted
    // preset's rules as written would show allows the gate never gives.
    std::string Describe(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const McpPermissionPolicy*>(layer);
        const auto name = [](PermissionMode mode) { return std::string(tools::mode_name(mode)); };
        std::string out = "default=" + name(policy.default_mode);
        for (const auto& [server, mode] : std::map<std::string, PermissionMode>(
                 policy.per_server.begin(), policy.per_server.end())) {
            (void)mode;
            out += " " + server + "=" + name(ResolveMcpToolMode(policy, server, McpGroup(server),
                                                               nullptr, LocalityOf(server)));
        }
        for (const auto& [transport, mode] : std::map<std::string, PermissionMode>(
                 policy.per_transport.begin(), policy.per_transport.end())) {
            out += " transport " + transport + "=" + name(mode);
        }
        std::map<std::string, PermissionMode> tools(policy.operator_tools.begin(),
                                                    policy.operator_tools.end());
        tools.insert(policy.preset_tools.begin(), policy.preset_tools.end());
        for (const auto& [tool, mode] : tools) {
            (void)mode;
            const std::string server = McpServerOf(tool);
            out += " tool " + tool + "=" +
                   name(ResolveMcpToolMode(policy, server, tool, nullptr, LocalityOf(server)));
        }
        std::map<std::string, PermissionMode> signals(policy.signals.begin(), policy.signals.end());
        signals.insert(policy.preset_signals.begin(), policy.preset_signals.end());
        for (const auto& [key, mode] : signals) {
            (void)mode;
            const auto slash = key.find('/');
            const auto resolved = policy.signal_mode(
                key.substr(0, slash),
                slash == std::string::npos ? std::string() : key.substr(slash + 1));
            if (resolved) out += " signal " + key + "=" + name(*resolved);
        }
        return out;
    }

    // As tool globs the model calls, each folded the way Resolve folds it.
    // Signals are inbound, not the model's calls: left out.
    tools::ModelRules DescribeForModel(const void* layer) const override {
        if (layer == nullptr) return {};
        const auto& policy = *static_cast<const McpPermissionPolicy*>(layer);
        const auto fold = [&policy](PermissionMode own, std::optional<PermissionMode> preset) {
            return preset && (policy.preset_trusted || *preset < own) ? *preset : own;
        };
        // The operator's answer for a server before any tool rule, as
        // ResolveMcpToolMode reads it: its transport's rule when its
        // locality is known, else the default.
        const auto operator_server_mode = [&](const std::string& server) {
            if (locality_of_) {
                if (const auto locality = locality_of_(server)) {
                    const auto it = policy.per_transport.find(*locality);
                    if (it != policy.per_transport.end()) return it->second;
                }
            }
            return policy.default_mode;
        };
        tools::ModelRules out;
        out.entries.push_back({"`" + std::string(kMcpPrefix) + "*`", policy.default_mode, {}});
        for (const auto& [transport, mode] : std::map<std::string, PermissionMode>(
                 policy.per_transport.begin(), policy.per_transport.end())) {
            out.entries.push_back({"tools of " + transport + " servers", mode, {}});
        }
        // per_server holds the preset's server rules.
        for (const auto& [server, mode] : std::map<std::string, PermissionMode>(
                 policy.per_server.begin(), policy.per_server.end())) {
            out.entries.push_back(
                {"`" + McpGroup(server) + "*`", fold(operator_server_mode(server), mode), {}});
        }
        std::map<std::string, PermissionMode> ruled(policy.operator_tools.begin(),
                                                    policy.operator_tools.end());
        for (const auto& [tool, mode] : policy.preset_tools) ruled.emplace(tool, mode);
        for (const auto& [tool, unused] : ruled) {
            (void)unused;
            const std::string server = McpServerOf(tool);
            const auto own_tool = policy.operator_tools.find(tool);
            const PermissionMode own = own_tool != policy.operator_tools.end()
                                           ? own_tool->second
                                           : operator_server_mode(server);
            std::optional<PermissionMode> preset;
            if (const auto it = policy.preset_tools.find(tool); it != policy.preset_tools.end()) {
                preset = it->second;
            } else if (const auto it = policy.per_server.find(server);
                       it != policy.per_server.end()) {
                preset = it->second;
            }
            out.entries.push_back({"`" + tool + "`", fold(own, preset), {}});
        }
        return out;
    }

private:
    std::optional<std::string> LocalityOf(const std::string& server) const {
        return locality_of_ ? locality_of_(server) : std::nullopt;
    }

    McpLocalityFn locality_of_;
    McpChannelFn is_channel_;
};

}  // namespace

std::optional<PermissionMode> McpPermissionPolicy::signal_mode(std::string_view channel,
                                                               std::string_view signal) const {
    const auto lookup = [&](const std::unordered_map<std::string, PermissionMode>& rules)
        -> std::optional<PermissionMode> {
        for (const std::string& key : {std::string(channel) + "/" + std::string(signal),
                                       std::string(channel), std::string("*")}) {
            if (auto it = rules.find(key); it != rules.end()) return it->second;
        }
        return std::nullopt;
    };
    const auto operator_mode = lookup(signals);
    const auto preset_mode = lookup(preset_signals);
    // An untrusted preset may only narrow the operator's answer for this
    // signal (no rule = delivered, so any value there narrows).
    if (!preset_mode) return operator_mode;
    if (!operator_mode) return preset_mode;
    return tools::most_restrictive(*preset_mode, *operator_mode);
}

McpPermissionPolicy BuildMcpPolicy(
    const std::unordered_map<std::string, PermissionMode>& preset_per_server,
    PermissionMode global_default_mode, bool preset_trusted) {
    McpPermissionPolicy policy;
    for (const auto& [server, mode] : preset_per_server) {
        // Verbatim: an untrusted preset's rule is folded with the operator's
        // whole answer (transport and tool rules included) at resolve time.
        policy.per_server[server] = mode;
    }
    policy.preset_trusted = preset_trusted;
    policy.default_mode = global_default_mode;
    return policy;
}

PermissionMode ResolveMcpToolMode(const McpPermissionPolicy& mcp_policy,
                                  std::string_view server_name, std::string_view tool_name,
                                  tools::PermissionReason* reason,
                                  std::optional<std::string_view> locality) {
    const auto find = [](const std::unordered_map<std::string, PermissionMode>& rules,
                         std::string_view key) {
        const auto it = rules.find(std::string(key));
        return it == rules.end() ? std::optional<PermissionMode>() : it->second;
    };
    // The model's words: what a rule governs, never where it is written.
    const std::string server_subject = "the `" + std::string(server_name) + "` server's tools";
    const std::string tool_subject = "`" + std::string(tool_name) + "`";
    // The operator's answer: its rule on the tool, else the server's
    // transport or the default.
    PermissionMode operator_mode = mcp_policy.default_mode;
    std::string operator_subject = server_subject;
    std::string operator_why = rule_text("mcp default", server_name, operator_mode);
    if (locality) {
        if (const auto transport = find(mcp_policy.per_transport, *locality)) {
            operator_mode = *transport;
            operator_why = rule_text("mcp transport " + std::string(*locality), server_name,
                                     operator_mode);
        }
    }
    if (const auto tool = find(mcp_policy.operator_tools, tool_name)) {
        operator_mode = *tool;
        operator_why = rule_text("plugins.d/mcp.json", tool_name, operator_mode);
        operator_subject = tool_subject;
    }
    // The preset's answer, when it speaks: its rule on the tool, else on the
    // server. The preset layer beats the operator's, as everywhere -- but an
    // untrusted (project-local) preset may only narrow it.
    std::optional<PermissionMode> preset_mode;
    std::string preset_why;
    std::string preset_subject;
    if (const auto tool = find(mcp_policy.preset_tools, tool_name)) {
        preset_mode = *tool;
        preset_why = rule_text("preset", tool_name, *tool);
        preset_subject = tool_subject;
    } else if (const auto server = find(mcp_policy.per_server, server_name)) {
        preset_mode = *server;
        preset_why = rule_text("preset mcp server", server_name, *server);
        preset_subject = server_subject;
    }
    PermissionMode mode = operator_mode;
    std::string why = operator_why;
    std::string subject = operator_subject;
    if (preset_mode && (mcp_policy.preset_trusted || *preset_mode < operator_mode)) {
        mode = *preset_mode;
        why = mcp_policy.preset_trusted ? preset_why : "project preset: " + preset_why;
        subject = preset_subject;
    }
    if (reason != nullptr) *reason = {std::move(why), tools::model_rule_text(subject, mode)};
    return mode;
}

std::shared_ptr<const tools::PermissionModel> MakeMcpPermissionModel(McpLocalityFn locality_of,
                                                                     McpChannelFn is_channel) {
    return std::make_shared<const McpPermissionModel>(std::move(locality_of),
                                                      std::move(is_channel));
}

tools::BoundPermissionModel BindMcpPermissionModel(McpPermissionPolicy policy) {
    return tools::BoundPermissionModel{
        std::string(kMcpPluginName), MakeMcpPermissionModel(),
        std::make_shared<const McpPermissionPolicy>(std::move(policy))};
}

}  // namespace minimal::mcp
