#pragma once

// A plugin's permission SPEC: the declarative way a plugin says how its tools
// are permissioned and what their defaults are. Declared in the plugin's
// `permission.hpp` and nowhere else, so "what can be configured, and what is
// the default" is always one file away (scripts/check_permission_specs.py
// enforces it for the bundled plugins).
//
// Core turns a spec plus two slices into per-tool rules (PermissionPolicy):
//
//   spec default  <  operator: plugins.d/<plugin>.json "permissions"
//                 <  preset:   `plugins: - <plugin>: {...}` / `tools: - <tool>: {...}`
//
// The more specific layer wins, and a key a layer sets REPLACES the lower
// layer's value for that key wholesale -- lists are never merged, so what a
// preset says for a key is the whole rule for it. Within one layer a
// tool-level key beats the plugin-level one.
//
// The standard slice shape (the same in both places):
//
//   "ask"                                   shorthand for {"default": "ask"}
//   { "default": "allow"|"ask"|"deny",     the mode when no pattern wins
//     "allow": [glob...], "ask": [...], "deny": [...],   pattern rules
//     "out_of_workdir": mode | {default, allow, ask, deny},
//                                           paths outside the project (absolute globs)
//     "<tool>": mode | {same keys} }        one tool of this plugin
//
// Pattern rules exist only for tools whose spec names a subject (a path or a
// command line); `out_of_workdir` only for path-bearing tools. Anything else
// is a load error naming the key. A plugin whose tools need a differently
// shaped model (per-host, per-server, per-skill rules) registers a
// PermissionModel instead (permission_model.hpp) and owns its slice whole.

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/tools/permission.hpp"

namespace minimal::tools {

// What a tool's pattern rules match.
enum class PatternSubjectKind {
    kNone,     // no patterns: only `default` applies
    kPath,     // the call's canonical absolute path (`**/.env`)
    kCommand,  // the command line and its stages (`git status`, `rm *`)
};

struct ToolPermissionSpec {
    std::string tool;  // the permission key (the unaliased tool name)
    PermissionMode mode = PermissionMode::Ask;
    PatternSubjectKind patterns = PatternSubjectKind::kNone;
    // Path-bearing: the call's path is classified against the project root
    // and the `out_of_workdir` rule applies outside it.
    bool path_confined = false;
    // Default deny globs (the dotenv rules); replaced by a layer that sets `deny`.
    std::vector<std::string> deny;
    // A rule that refines a sibling's rather than standing alone (bash_redirect
    // refines bash): only its OWN tool-level keys apply to it -- plugin-level
    // keys are the sibling's -- and while no layer sets its `default`, its
    // mode is the sibling's resolved mode. So inside the project a config
    // that never names it answers exactly as the sibling would, and its
    // patterns only ever add to that. While no layer sets its
    // `out_of_workdir` mode, outside the project it answers the stricter of
    // the spec's `out_of_workdir` and the sibling's mode: a write outside
    // asks however freely the sibling runs, as it does for the write tool.
    std::string mode_of;
};

struct PermissionSpec {
    std::vector<ToolPermissionSpec> tools;
    // The default `out_of_workdir` mode of this plugin's path-confined tools.
    PermissionMode out_of_workdir = PermissionMode::Ask;
};

// --- Core side ---------------------------------------------------------------

// One layer's settings for one rule, as written.
struct RuleKeys {
    std::optional<PermissionMode> mode;  // `default`
    std::optional<std::vector<std::string>> allow, ask, deny;
    bool empty() const { return !mode && !allow && !ask && !deny; }
};

struct ToolSliceKeys {
    RuleKeys call;
    std::optional<RuleKeys> outside;  // `out_of_workdir`
};

// A parsed standard slice.
struct StandardSlice {
    ToolSliceKeys plugin;                         // plugin-level keys
    std::map<std::string, ToolSliceKeys> tools;   // per-tool keys
};

// Parses and validates a standard slice against `spec`. Null -> empty.
// Throws std::runtime_error naming `where` and the offending key.
StandardSlice ParseStandardSlice(const PermissionSpec& spec, const nlohmann::json& slice,
                                 std::string_view where);

// One spec's tools resolved over the two layers (either may be null).
// `plugin` names the spec in explanations ("tools-fs default").
std::unordered_map<std::string, ToolRule> ResolveSpec(const PermissionSpec& spec,
                                                      std::string_view plugin,
                                                      const StandardSlice* operator_slice,
                                                      const StandardSlice* preset_slice);

// The `/config` form fields of a standard slice, in the plugin-config schema
// shape (DescribeConfig): one entry per key with its default and choices.
nlohmann::json DescribeStandardSlice(const PermissionSpec& spec);

// One line per tool for `/permissions`: "read=allow (tools-fs default), 2 patterns".
std::vector<std::string> DescribeRules(const std::unordered_map<std::string, ToolRule>& rules);

// One permission model's rules as the permissions brief shows them to the
// MODEL (PermissionModel::DescribeForModel): what the model calls, and the
// mode the gate answers for it. Structured, so the brief filters on the mode
// and core words every model's line the same way.
struct ModelRuleEntry {
    // In the names the model calls -- "`mcp__gh__*`", "tools of local
    // servers", "`style`" -- never a config key, preset or plugin name.
    std::string subject;
    PermissionMode mode = PermissionMode::Ask;
    std::string note;  // optional, shown after the mode: "already in your context"
};
struct ModelRules {
    // What every entry is about ("web_fetch and web_search, by host"); may
    // be empty when the subjects say it themselves (tool globs).
    std::string scope;
    std::vector<ModelRuleEntry> entries;
};

// "<scope>: <subject>=<mode> (<note>), ..." -- one brief line.
std::string RenderModelRules(const ModelRules& rules);

// The body of an allow-only session's permissions section (the
// permissions-brief plugin): what each of `keys` (the permission keys of the
// tools the model sees) may do, ask folded to deny as AllowOnly folds it. Nobody can answer a prompt there, so
// a model that learns the edges by being denied spends its turns on it -- a
// review-lead retried a denied command in variation after variation. Tools a
// permission model claims are left to `models` (one per model, its
// DescribeForModel). `narrowed`: an operator-only floor or a parent ceiling
// may deny more than these rules say.
std::string DescribeAllowOnly(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                              const std::vector<ModelRules>& models, bool narrowed);

// The body of any other session's permissions section: only what no prompt
// can approve -- a tool whose mode denies (and its exceptions), the patterns
// that deny within a tool that otherwise runs or asks, the same outside the
// project. A model told nothing found a deny by hitting it, and a bare
// denial sent it probing variations instead of working. Tools with nothing
// denied are left out, and so is a model's line (its whole rule) with no
// entry that denies. Empty when nothing is denied.
std::string DescribeDenied(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                           const std::vector<ModelRules>& models, bool narrowed);

}  // namespace minimal::tools
