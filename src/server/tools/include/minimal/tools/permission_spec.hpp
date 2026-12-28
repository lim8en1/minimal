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
    std::vector<std::string> deny{};
    // A rule that refines a sibling's rather than standing alone (bash_redirect
    // refines bash): only its OWN tool-level keys apply to it -- plugin-level
    // keys are the sibling's -- and while no layer sets its `default`, its
    // mode is the sibling's resolved mode. So inside the project a config
    // that never names it answers exactly as the sibling would, and its
    // patterns only ever add to that. While no layer sets its
    // `out_of_workdir` mode, outside the project it answers the stricter of
    // the spec's `out_of_workdir` and the sibling's mode: a write outside
    // asks however freely the sibling runs, as it does for the write tool.
    std::string mode_of{};
    // What the model's permissions brief says once, after all its lines,
    // where this rule is listed: how the plugin reads the subject its patterns
    // match, when the lines alone leave the model to find it by being
    // denied (BriefNote, permission.hpp). Copied onto the resolved rule.
    BriefNote brief_note{};
    // A rule that takes only its OWN tool-level keys, with a mode of its own
    // (bash_read, a path rule beside bash's command rule): the plugin-level
    // keys are a sibling's, of another subject kind -- command globs would
    // be matched against paths. The plugin-level `out_of_workdir` still
    // applies, as to every path rule of the plugin. Implied by mode_of.
    bool own_keys_only = false;
    // The tool only reads the path it names (a file reader, a search, the
    // reads a command names). Outside the project, a path under a read root
    // a plugin contributes (ToolRegistry::AddReadRoots) is not judged by the
    // `out_of_workdir` default mode -- its patterns and the call rule still
    // apply. Never set for a rule that writes.
    bool reads_only = false;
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
// and words every model's line the same way.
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

}  // namespace minimal::tools
