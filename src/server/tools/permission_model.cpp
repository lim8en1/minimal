#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_model_util.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

#include "minimal/tools/tool_registry.hpp"

namespace minimal::tools {
namespace {

std::string OwnerLabel(const std::string& owner) {
    return owner.empty() || owner == kCorePermissionOwner ? "core" : "plugin '" + owner + "'";
}

// A slice member, or null when the slices object does not carry one. By
// reference: every reader only reads it, and a copy per model per resolve
// deep-copies the whole slice for nothing.
const nlohmann::json& SliceFor(const nlohmann::json& slices, const std::string& name) {
    static const nlohmann::json kAbsent;
    if (!slices.is_object()) return kAbsent;
    const auto it = slices.find(name);
    return it == slices.end() ? kAbsent : *it;
}

// The spec entry governing `key` -- the tool's bare name, or its qualified
// permission key ("<owner>.<name>") when another plugin registers the same name.
const ToolPermissionSpec* SpecEntry(const PermissionSpec& spec, const std::string& owner,
                                    std::string_view key) {
    for (const auto& entry : spec.tools) {
        if (entry.tool == key || owner + "." + entry.tool == key) return &entry;
    }
    return nullptr;
}

// The permission key a registration answers to at runtime -- what models'
// Claims and spec lookups see when it is called: qualified when name
// resolution qualified it (another plugin registers the name), else bare.
// Checking the bare name instead reported a false foreign claim for a
// contested name and missed a model claiming another plugin's qualified key.
class PermissionKeyOf {
public:
    explicit PermissionKeyOf(const ToolRegistry& tools) {
        for (auto& key : tools.PermissionKeys()) live_.insert(std::move(key));
    }
    std::string operator()(const ToolRegistry::Attribution& attr) const {
        std::string qualified = attr.plugin_name + "." + attr.tool_name;
        return live_.count(qualified) ? qualified : attr.tool_name;
    }

private:
    std::set<std::string> live_;
};

}  // namespace

const BoundPermissionModel* FindClaimant(const PermissionModels& models,
                                         std::string_view permission_key) {
    for (const auto& bound : models) {
        if (bound.model && bound.model->Claims(permission_key)) return &bound;
    }
    return nullptr;
}

ModelFacingRules RulesForModel(const PermissionModels& models,
                               const std::vector<std::string>& keys) {
    ModelFacingRules out;
    std::vector<const BoundPermissionModel*> described;
    std::vector<const BoundPermissionModel*> empty;
    for (const auto& key : keys) {
        const BoundPermissionModel* claimant = FindClaimant(models, key);
        if (claimant == nullptr) {
            out.spec_keys.push_back(key);
            continue;
        }
        if (std::find(described.begin(), described.end(), claimant) == described.end()) {
            described.push_back(claimant);
            // Plugin code: a throwing model loses its own line (its keys
            // stay named, undescribed), not every other model's and the
            // spec's with it.
            ModelRules rules;
            try {
                rules = claimant->model->DescribeForModel(claimant->layer.get());
            } catch (...) {
                rules = {};
            }
            if (!rules.entries.empty()) {
                out.model_rules.push_back(std::move(rules));
            } else {
                empty.push_back(claimant);
            }
        }
        if (std::find(empty.begin(), empty.end(), claimant) != empty.end()) {
            out.undescribed_keys.push_back(key);
        }
    }
    return out;
}

bool PermissionModelRegistry::Register(std::shared_ptr<const PermissionModel> model) {
    // One model per plugin, keyed by the plugin itself: a model registered
    // outside a plugin's registration window has no owner to key on.
    if (!model || attribution().empty()) return false;
    return AttributedRegistry::Register(attribution(), std::move(model));
}

bool PermissionModelRegistry::RegisterSpec(PermissionSpec spec) {
    const std::string owner =
        attribution().empty() ? std::string(kCorePermissionOwner) : attribution();
    specs_.SetAttribution(attribution());
    const bool registered = specs_.Register(owner, std::move(spec));
    specs_.ClearAttribution();
    return registered;
}

const PermissionSpec* PermissionModelRegistry::FindSpec(std::string_view owner) const {
    return specs_.FindEntry(owner);
}

std::vector<std::string> PermissionModelRegistry::SpecOwners() const { return specs_.kinds(); }

std::optional<std::string> PermissionModelRegistry::OwnerOfTool(
    std::string_view tool,
    const std::map<std::string, std::vector<std::string>>& keys_by_plugin) const {
    for (const auto& owner : specs_.kinds()) {
        if (SpecEntry(*specs_.FindEntry(owner), owner, tool) == nullptr) continue;
        // A bare key is not this owner's when its copy of the name was
        // aliased away and answers to "<owner>.<tool>": the bare key is the
        // other claimant's, and a rule routed here would govern nothing.
        if (const auto owned = keys_by_plugin.find(owner); owned != keys_by_plugin.end()) {
            const std::string qualified = owner + "." + std::string(tool);
            if (std::find(owned->second.begin(), owned->second.end(), qualified) !=
                owned->second.end()) {
                continue;
            }
        }
        return owner;
    }
    for (const auto& name : kinds()) {
        if ((*FindEntry(name))->Claims(tool)) return name;
    }
    return std::nullopt;
}

PermissionModels PermissionModelRegistry::Bind(const nlohmann::json& operator_slices,
                                               const nlohmann::json& preset_slices,
                                               bool preset_trusted) const {
    PermissionModels out;
    for (const auto& name : kinds()) {
        const auto& model = *FindEntry(name);
        try {
            out.push_back(BoundPermissionModel{
                name, model,
                model->BuildLayer(SliceFor(operator_slices, name), SliceFor(preset_slices, name),
                                  preset_trusted)});
        } catch (const std::exception& e) {
            throw std::runtime_error("permissions for '" + name + "': " + e.what());
        } catch (...) {
            throw std::runtime_error("permissions for '" + name + "': unrecognized exception");
        }
    }
    return out;
}

PermissionPolicy PermissionModelRegistry::BuildPolicy(
    const nlohmann::json& operator_slices, const nlohmann::json& preset_slices,
    bool preset_trusted,
    const std::map<std::string, std::vector<std::string>>& keys_by_plugin) const {
    PermissionPolicy policy;
    PermissionPolicy operator_only;
    for (const auto& owner : specs_.kinds()) {
        const PermissionSpec& spec = *specs_.FindEntry(owner);
        const StandardSlice from_operator = ParseStandardSlice(
            spec, SliceFor(operator_slices, owner), "plugins.d/" + owner + ".json: permissions");
        const StandardSlice from_preset =
            ParseStandardSlice(spec, SliceFor(preset_slices, owner), "plugins: " + owner);
        const auto owned = keys_by_plugin.find(owner);
        // Keyed qualified: another plugin registers the name too and this
        // one's copy was aliased away, so the bare key is the other's.
        const auto keyed_qualified = [&](const std::string& qualified) {
            return owned != keys_by_plugin.end() &&
                   std::find(owned->second.begin(), owned->second.end(), qualified) !=
                       owned->second.end();
        };
        // Under the key name resolution gave it, alone: the qualified one
        // ("<plugin>.<name>") when this owner's copy was aliased away from a
        // contested name, else the bare one. Both, as before, listed every
        // tool twice in /permissions. The bare emplace is first-wins: taking
        // it regardless handed the alphabetically first owner's rule to the
        // tool that does hold the bare key.
        const auto add = [&owner, &keyed_qualified](
                             PermissionPolicy& into,
                             std::unordered_map<std::string, ToolRule> rules) {
            for (auto& [tool, rule] : rules) {
                const std::string qualified = owner + "." + tool;
                into.tools.emplace(keyed_qualified(qualified) ? qualified : tool, std::move(rule));
            }
        };
        add(policy, ResolveSpec(spec, owner, &from_operator, &from_preset));
        if (!preset_trusted) add(operator_only, ResolveSpec(spec, owner, &from_operator, nullptr));
    }
    if (!preset_trusted) {
        policy.operator_only = std::make_shared<const PermissionPolicy>(std::move(operator_only));
    }
    return policy;
}

std::vector<std::string> PermissionModelRegistry::ValidateClaims(const ToolRegistry& tools) const {
    std::vector<std::string> errors;
    const auto models = kinds();
    const auto spec_owners = specs_.kinds();
    const auto registers = [&tools](const std::string& plugin, const std::string& tool) {
        return std::any_of(tools.attributions().begin(), tools.attributions().end(),
                           [&](const ToolRegistry::Attribution& attr) {
                               return attr.plugin_name == plugin && attr.tool_name == tool;
                           });
    };
    const PermissionKeyOf key_of(tools);
    for (const auto& attr : tools.attributions()) {
        const std::string key = key_of(attr);
        // (owner, label) of every claimant.
        std::vector<std::pair<std::string, std::string>> claimants;
        for (const auto& name : models) {
            if ((*FindEntry(name))->Claims(key)) {
                claimants.emplace_back(*OwnerOf(name), "permission model '" + name + "'");
            }
        }
        for (const auto& owner : spec_owners) {
            if (SpecEntry(*specs_.FindEntry(owner), owner, key) == nullptr) continue;
            const std::string& spec_plugin = *specs_.OwnerOf(owner);
            // A spec names its own plugin's tools. Another plugin's tool of the
            // same name is a claim only when the spec's own plugin does not
            // register that name too -- then both keys are qualified and each
            // spec governs its own.
            if (spec_plugin != attr.plugin_name && registers(spec_plugin, attr.tool_name)) {
                continue;
            }
            claimants.emplace_back(spec_plugin, "permission spec of '" + owner + "'");
        }
        if (claimants.size() > 1) {
            std::string joined;
            for (const auto& [_, label] : claimants) joined += (joined.empty() ? "" : ", ") + label;
            errors.push_back("tool '" + attr.tool_name + "' is claimed by several (" + joined +
                             ") -- disable one of the plugins");
            continue;
        }
        if (claimants.empty()) continue;
        const auto& [owner, label] = claimants.front();
        if (owner != attr.plugin_name) {
            errors.push_back(label + " (" + OwnerLabel(owner) + ") claims tool '" + attr.tool_name +
                             "' registered by " + OwnerLabel(attr.plugin_name) +
                             " -- a plugin may only govern its own tools");
        }
    }
    return errors;
}

std::vector<std::string> PermissionModelRegistry::UnclaimedTools(const ToolRegistry& tools) const {
    std::vector<std::string> out;
    const PermissionKeyOf key_of(tools);
    const auto keys_by_plugin = tools.PermissionKeysByPlugin();
    for (const auto& attr : tools.attributions()) {
        if (!OwnerOfTool(key_of(attr), keys_by_plugin)) out.push_back(attr.tool_name);
    }
    return out;
}

}  // namespace minimal::tools
