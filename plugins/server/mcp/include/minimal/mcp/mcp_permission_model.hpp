#pragma once

// The MCP permission model (tools/permission_model.hpp): claims every
// mcp__<server>__<tool> name and answers with the server's mode, refined by a
// rule on the tool's full name. Core folds everything else around it
// (subagent ceiling, run modes, grants, advisor, the human).
//
// Slices, keyed by this plugin's name ("mcp"):
//   plugins.d/mcp.json "permissions"  {"default": "<mode>",
//                                      "transport": {"local": "<mode>", "remote": "<mode>"},
//                                      "tools": {"mcp__<server>__<tool>": "<mode>"},
//                                      "signals": {"<channel>/<signal>|<channel>|*": "<mode>"}}
//   preset `plugins: - mcp: {...}`    {"servers": {"<server>": "<mode>"},
//                                      "tools": {...}, "signals": {...}}
// A tool's mode: the preset's rule on its full name, else the preset's rule
// on its server; else the operator's rule on its full name, else its
// server's transport (local = stdio, remote = http), else the default
// (permission.hpp). An untrusted (project-local) preset's answer only
// narrows the operator's. A
// channel signal (ResolveSubject, kind "signal") resolves by its own key,
// then its channel, then "*"; no rule = delivered (the subscription
// consented). An untrusted (project-local) preset only narrows.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_model.hpp"

#include "../../../permission.hpp"

namespace minimal::mcp {

struct McpPermissionPolicy {
    std::unordered_map<std::string, tools::PermissionMode> per_server;
    std::unordered_map<std::string, tools::PermissionMode> per_transport;  // "local"/"remote"
    // The operator's signal rules, with a trusted preset's written over
    // them; an untrusted preset's stay apart (preset_signals) and fold with
    // the operator's resolved answer per signal, as its tool rules do.
    std::unordered_map<std::string, tools::PermissionMode> signals;
    std::unordered_map<std::string, tools::PermissionMode> preset_signals;
    // Rules on a tool's full mcp__ name: the preset's, and the operator's.
    std::unordered_map<std::string, tools::PermissionMode> preset_tools;
    std::unordered_map<std::string, tools::PermissionMode> operator_tools;
    bool preset_trusted = true;
    tools::PermissionMode default_mode = kDefaultServerMode;

    // nullopt: no rule for this signal.
    std::optional<tools::PermissionMode> signal_mode(std::string_view channel,
                                                     std::string_view signal) const;
};

// Seeds an McpPermissionPolicy from its two config layers. An UNTRUSTED
// (project-local) preset's rules are kept as written and folded at resolve
// time with the operator's whole answer, so the preset may only narrow --
// `{server: allow}` cannot auto-approve what the operator's default,
// transport or tool rule holds back.
McpPermissionPolicy BuildMcpPolicy(
    const std::unordered_map<std::string, tools::PermissionMode>& preset_per_server,
    tools::PermissionMode global_default_mode, bool preset_trusted);

// One MCP tool's mode (see the precedence above): a rule on the full name
// (`mcp__<server>__<tool>`) lets `get_issue` be allowed while `delete_repo`
// asks. `reason` gets the deciding rule in both registers: the operator's
// words say where it is written, the model's only what it governs.
tools::PermissionMode ResolveMcpToolMode(const McpPermissionPolicy& mcp_policy,
                                         std::string_view server_name,
                                         std::string_view tool_name,
                                         tools::PermissionReason* reason = nullptr,
                                         std::optional<std::string_view> locality = std::nullopt);

// `locality_of` answers a server's "local"/"remote" (the plugin passes its
// manager's); without one the transport dimension never applies. It answers
// for a channel too, so `is_channel` tells the two apart for the lint (the
// manager's built channels, a channels.json entry skipped for a name
// collision not among them): a `signals` key must name a channel, a `tools`
// or `servers` rule must not. Without one the lint checks the signals keys'
// shape only.
using McpLocalityFn = std::function<std::optional<std::string>(std::string_view server)>;
using McpChannelFn = std::function<bool(std::string_view name)>;
std::shared_ptr<const tools::PermissionModel> MakeMcpPermissionModel(McpLocalityFn locality_of = {},
                                                                     McpChannelFn is_channel = {});

// This plugin's registry key: the model's name, and its slices' key.
inline constexpr std::string_view kMcpPluginName = "mcp";

// Binds the model to an already-built policy -- for tests and callers that
// hold an McpPermissionPolicy directly.
tools::BoundPermissionModel BindMcpPermissionModel(McpPermissionPolicy policy);

}  // namespace minimal::mcp
