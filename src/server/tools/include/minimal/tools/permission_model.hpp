#pragma once

// Plugin-owned permissions: core owns the permission MACHINERY, a plugin owns
// the permission rules for the tools it registered. Two ways to own them:
//
//   - a PermissionSpec (permission_spec.hpp): declarative defaults in the
//     standard slice shape -- a default mode, pattern rules, out_of_workdir.
//     Most plugins. Core resolves it.
//   - a PermissionModel (below): a plugin whose tools need a differently
//     shaped model (per-host rules for a web fetcher, per-server modes for
//     MCP tools, per-skill rules) CLAIMS its tools and answers for them
//     itself, from a slice whose shape it owns.
//
// Everything around the answer stays core and cannot be bypassed:
//
//   - the subagent ceiling: core resolves the same model (or spec rules) a
//     second time against the PARENT's layer and takes the most_restrictive
//     meet -- models never see ceilings;
//   - the tool's own mode_override_for narrowing, the run mode, session grants
//     and the grant filter, hooks, the advisor, and the human prompt;
//   - fail-closed: a model that throws resolves to Deny, naming the model.
//
// Why this does not widen trust: a plugin already runs arbitrary code
// in-process and its tools' execute() can do anything. Ruling on its OWN tools
// adds no power it did not have. What a plugin may NOT do is rule on another
// plugin's tools -- the startup sanity check makes a foreign claim fatal
// (PermissionModelRegistry::ValidateClaims).
//
// Configuration: a plugin's slice is the `"permissions"` member of its
// plugins.d/<plugin>.json (the operator's, for every agent) and the slice on
// its `plugins:` entry in a preset's frontmatter. The preset wins.
// `preset_trusted` is false for a project-local (repo-shipped) preset, which
// may only narrow -- a model enforces that for its own slice, as core does for
// spec rules (PermissionPolicy::operator_only).

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/plugins/attributed_registry.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools {

class Tool;
struct ToolContext;
class ToolRegistry;

// One model's per-preset configuration, built by BuildLayer and read back only
// by the same model (which knows its concrete type). Immutable and shared: a
// preset's layer and every session's copy of it are one object.
using PermissionLayer = std::shared_ptr<const void>;

// Everything one Resolve call may consult. Borrowed for the call only.
struct PermissionQuery {
    const Tool& tool;
    // The PERMISSION key (the non-alias name) -- what claims key on, so an
    // alias never changes which model governs a tool.
    std::string_view permission_key;
    const nlohmann::json& input;
    const ToolContext& ctx;
    // This model's layer at the scope being resolved (this session's, or the
    // parent's for the ceiling). Null when the scope has none.
    const void* layer = nullptr;
};

// Something other than a tool call that a plugin wants gated: an inbound
// signal, a resource read, ... `kind` and `key` are the owner's vocabulary
// ("signal", "ci/build.completed"); `attributes` carry whatever its model
// decides on (host, transport, ...). Core never interprets them.
struct PermissionSubject {
    std::string kind;
    std::string key;
    nlohmann::json attributes = nlohmann::json::object();
};

// Everything one ResolveSubject call may consult. Borrowed for the call only.
struct SubjectQuery {
    const PermissionSubject& subject;
    const void* layer = nullptr;
};

struct PermissionAnswer {
    PermissionMode mode = PermissionMode::Ask;
    // The rule that decided, in the words a prompt and the log show the
    // operator ("mcp default gh=ask", "host `*.internal`=deny"): may name
    // where it is written.
    std::string why;
    // The same rule in the words a denial shows the MODEL: no config file,
    // preset or key name (model_rule_text, permission.hpp). Empty: core
    // substitutes model_rule_text("this call", mode) -- the mode, no rule.
    std::string model_why;
};

class PermissionModel {
public:
    virtual ~PermissionModel() = default;

    // True for tools this model governs. Must answer only for tools the
    // registering plugin owns (ValidateClaims enforces it at startup). Cheap
    // and pure: it runs on every gated call.
    virtual bool Claims(std::string_view permission_key) const = 0;

    // Builds a preset's layer from the operator's slice (plugins.d
    // "permissions") and the preset's; either may be null (absent). Throws
    // on a malformed slice -- surfaced as that preset's load error.
    virtual PermissionLayer BuildLayer(const nlohmann::json& operator_slice,
                                       const nlohmann::json& preset_slice,
                                       bool preset_trusted) const = 0;

    // The mode of one claimed invocation. Pure; runs on the session worker
    // per gated call. May throw -- core answers Deny.
    virtual PermissionAnswer Resolve(const PermissionQuery& query) const = 0;

    // Resolves a NON-tool subject this model's plugin submitted (see
    // ToolExecutor::CheckSubject). nullopt: no rule here -- the caller's
    // default stands. Pure; may throw -- core answers Deny.
    virtual std::optional<PermissionAnswer> ResolveSubject(const SubjectQuery& query) const {
        (void)query;
        return std::nullopt;
    }

    // Startup lint of this model's slices: what is well-formed but suspicious
    // (a name that matches nothing -- a typo, or content that is not
    // installed). One warning per finding, surfaced by the startup sanity
    // check; `preset_slice` is null for the operator's slice alone.
    // Malformed slices are BuildLayer's to reject, not this. Default: none.
    virtual std::vector<std::string> LintSlices(const nlohmann::json& operator_slice,
                                                const nlohmann::json& preset_slice) const {
        (void)operator_slice;
        (void)preset_slice;
        return {};
    }

    // One line for `/permissions show`. Default: nothing.
    virtual std::string Describe(const void* layer) const {
        (void)layer;
        return {};
    }

    // The same rules as the permissions brief shows them to the MODEL
    // (ModelRules, permission_spec.hpp): each entry the mode the gate
    // answers for a name the model calls -- a tool glob, a host, a skill --
    // never a config key, preset or plugin name (docs/PLUGINS.md "What a
    // tool tells the model"). The brief words the line and keeps it in a
    // denied brief when an entry's mode is AlwaysDeny. Default: no entries,
    // no line; a denied call still says why when it is made.
    virtual ModelRules DescribeForModel(const void* layer) const {
        (void)layer;
        return {};
    }

    // The `/config` form field for this model's `permissions` slice (the
    // DescribeConfig field shape), or null for none. Default: none.
    virtual nlohmann::json DescribeSlice() const { return nullptr; }
};

// A model together with one scope's layer: what an executor holds.
struct BoundPermissionModel {
    std::string name;  // the model's registry key (its plugin)
    std::shared_ptr<const PermissionModel> model;
    PermissionLayer layer;
};
using PermissionModels = std::vector<BoundPermissionModel>;

// The first bound model claiming `permission_key`, or null. ValidateClaims
// guarantees at most one exists for a statically registered tool.
const BoundPermissionModel* FindClaimant(const PermissionModels& models,
                                         std::string_view permission_key);

// A session's rules as the model's permissions brief describes them, over
// its whole binding: of `keys` (the permission keys of the tools the model
// sees), those no bound model claims, which their spec rule (the
// PermissionPolicy) describes; and once per bound model claiming any of the
// rest, its DescribeForModel -- a model with no entries left out. Nothing
// here names a plugin or a config key; the wording is the brief's.
struct ModelFacingRules {
    std::vector<std::string> spec_keys;
    std::vector<ModelRules> model_rules;
};
ModelFacingRules RulesForModel(const PermissionModels& models,
                               const std::vector<std::string>& keys);

// The owner name core's own spec registrations (spawn_subagent) carry.
inline constexpr std::string_view kCorePermissionOwner = "core";

// Every plugin's permission spec or model, keyed by the registering plugin's
// name -- one of each at most per plugin.
class PermissionModelRegistry
    : public plugins::AttributedRegistry<std::shared_ptr<const PermissionModel>> {
public:
    // A plugin's model: keyed by the plugin's own name (the loader's
    // attribution). A second model from the same plugin is a collision.
    bool Register(std::shared_ptr<const PermissionModel> model);

    // A plugin's spec, keyed the same way; registered outside a plugin's
    // window (core's own tools) it is keyed kCorePermissionOwner. A second
    // spec from one owner is a collision.
    bool RegisterSpec(PermissionSpec spec);

    // The owner whose spec or model governs `tool` (a permission key), or
    // nullopt. `keys_by_plugin` (ToolRegistry::PermissionKeysByPlugin) skips
    // an owner keyed qualified for a contested bare name: the bare key is
    // the other claimant's.
    std::optional<std::string> OwnerOfTool(
        std::string_view tool,
        const std::map<std::string, std::vector<std::string>>& keys_by_plugin = {}) const;
    const PermissionSpec* FindSpec(std::string_view owner) const;
    // Every owner with a spec, sorted.
    std::vector<std::string> SpecOwners() const;

    // Binds every registered model to one preset's slices. Both objects map
    // a plugin's name to its slice (absent -> null). Throws what a model's
    // BuildLayer throws, prefixed with the model's name.
    PermissionModels Bind(const nlohmann::json& operator_slices,
                          const nlohmann::json& preset_slices, bool preset_trusted) const;

    // Resolves every spec over the same slices into the per-tool rules
    // ToolExecutor consults. An untrusted preset's policy carries the
    // operator-only rules as its floor (PermissionPolicy::operator_only).
    // Throws on a malformed slice, naming the plugin. `keys_by_plugin`
    // (ToolRegistry::PermissionKeysByPlugin) says which owner of a contested
    // tool name holds its bare key; without it the first owner does.
    PermissionPolicy BuildPolicy(
        const nlohmann::json& operator_slices, const nlohmann::json& preset_slices,
        bool preset_trusted,
        const std::map<std::string, std::vector<std::string>>& keys_by_plugin = {}) const;

    // Startup check: every statically registered tool (ToolRegistry
    // attributions) is claimed by at most one spec or model, and only by
    // its own plugin's. One message per violation; empty when clean.
    std::vector<std::string> ValidateClaims(const ToolRegistry& tools) const;

    // Statically registered tools no spec or model governs: they ask.
    std::vector<std::string> UnclaimedTools(const ToolRegistry& tools) const;

    // A failed plugin's rollback: its model AND its spec go.
    void RemoveByAttribution(const std::string& plugin_name) {
        AttributedRegistry::RemoveByAttribution(plugin_name);
        specs_.RemoveByAttribution(plugin_name);
    }

private:
    plugins::AttributedRegistry<PermissionSpec> specs_;
};

}  // namespace minimal::tools
