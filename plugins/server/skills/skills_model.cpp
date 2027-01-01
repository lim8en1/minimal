#include "skills_model.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "permission.hpp"
#include "skill_tool.hpp"
#include "skills_preset.hpp"

namespace minimal::skills {
namespace {

using tools::PermissionAnswer;
using tools::PermissionMode;

const char* ModeName(SkillMode mode) {
    switch (mode) {
        case SkillMode::Preload: return "preload";
        case SkillMode::Allow: return "allow";
        case SkillMode::Ask: return "ask";
        case SkillMode::Deny: return "deny";
    }
    return "deny";
}

// What the operator's access gives the skills a preset entry `name` covers,
// looked up as ModeFor would for a skill that is (`learned`) or is not
// learned: the selector's own entry for `*` and `@learned`.
SkillMode OperatorMode(const SkillAccess& access, const std::string& name, bool learned) {
    if (name == "*") return ModeFor(access, "*", /*learned=*/false);
    if (name == kLearnedSelector) return ModeFor(access, std::string(), /*learned=*/true);
    return ModeFor(access, name, learned);
}

// An untrusted preset's entry, clamped to the operator's ceiling: never
// wider, and its preload only an allow unless the operator preloads too.
SkillMode Narrowed(SkillMode mode, SkillMode ceiling) {
    const SkillMode narrowed =
        mode == SkillMode::Preload && ceiling != SkillMode::Preload ? SkillMode::Allow : mode;
    return ClampMode(narrowed, ceiling);
}

}  // namespace

SkillMode SkillsLayer::ModeOf(const std::string& name, bool learned) const {
    if (learned) {
        if (const auto it = learned_access.find(name); it != learned_access.end()) {
            return it->second;
        }
    }
    return ModeFor(access, name, learned);
}

SkillAccess ResolveLayerForRoot(const SkillsLayer* layer, const std::vector<SkillMeta>& merged) {
    SkillAccess out;
    if (layer == nullptr) return out;
    for (const auto& meta : merged) {
        if (!meta.loaded) continue;
        const SkillMode mode = layer->ModeOf(meta.name, meta.learned);
        if (mode != SkillMode::Deny) out[meta.name] = mode;
    }
    return out;
}

namespace {

class SkillsPermissionModel final : public tools::PermissionModel {
public:
    SkillsPermissionModel(const SkillRegistry* registry, const plugins::ServiceRegistry* services)
        : registry_(registry), services_(services) {}

    bool Claims(std::string_view permission_key) const override {
        return permission_key == kSkillToolName;
    }

    // A preset's entry for a name replaces the operator's. An untrusted
    // (project-local) preset's entry is first clamped to what the operator
    // already gives that name (ClampMode), so such a preset may only narrow:
    // a repo cannot grant itself `"*": preload` and put every skill in its
    // own prompt. Preload is the widest mode, so its preload counts as an
    // allow unless the operator preloads that name too.
    tools::PermissionLayer BuildLayer(const nlohmann::json& global_slice,
                                      const nlohmann::json& preset_slice,
                                      bool preset_trusted) const override {
        auto layer = std::make_shared<SkillsLayer>();
        layer->access = DefaultSkillAccess();
        for (const auto& [name, mode] :
             ParseSkillAccess(global_slice, "plugins.d/skills.json: permissions")) {
            layer->access[name] = mode;
        }
        const SkillAccess operator_access = layer->access;
        for (const auto& [name, mode] : ParseSkillAccess(preset_slice, "plugins: skills")) {
            if (preset_trusted) {
                layer->access[name] = mode;
                continue;
            }
            layer->access[name] =
                Narrowed(mode, OperatorMode(operator_access, name, /*learned=*/false));
            const SkillMode as_learned =
                Narrowed(mode, OperatorMode(operator_access, name, /*learned=*/true));
            if (as_learned != layer->access[name]) layer->learned_access[name] = as_learned;
        }
        return layer;
    }

    PermissionAnswer Resolve(const tools::PermissionQuery& query) const override {
        const auto* layer = static_cast<const SkillsLayer*>(query.layer);
        if (layer == nullptr) {
            return {PermissionMode::AlwaysDeny, "no skills are configured",
                    "no skills are available in this session"};
        }
        const auto it = query.input.find("name");
        if (it == query.input.end() || !it->is_string() || it->get<std::string>().empty()) {
            // A malformed call: let execute answer it with its own error.
            return {PermissionMode::AlwaysAllow, "skill name missing", "skill name missing"};
        }
        const std::string name = it->get<std::string>();
        // The skill as this session sees it -- a learned one may have been
        // saved after the session started (the registry rescans), and one in
        // a memory scope the preset does not read is no skill of its own.
        const auto meta = registry_ != nullptr
                              ? FindSeen(*registry_, services_, query.ctx.project_root, name,
                                         query.ctx.preset_states)
                              : std::nullopt;
        const SkillMode mode = layer->ModeOf(name, meta && meta->learned);
        // The operator's words name the rule (`skills <name>=<mode>`); the
        // model's say what it means for the call.
        const std::string why = "skills " + name + "=" + ModeName(mode);
        const std::string subject = "the `" + name + "` skill";
        switch (mode) {
            case SkillMode::Allow:
                return {PermissionMode::AlwaysAllow, why,
                        tools::model_rule_text(subject, PermissionMode::AlwaysAllow)};
            case SkillMode::Ask:
                return {PermissionMode::Ask, why,
                        tools::model_rule_text(subject, PermissionMode::Ask)};
            // Preloads are rendered when the session starts: a skill saved
            // since matches the rule but is not in the context yet, and one
            // unknown or broken is never there. Said without the operator's
            // mode name (`preload` is config), and without claiming the skill
            // is there.
            case SkillMode::Preload:
                return {PermissionMode::AlwaysDeny, why + " (preloaded, never loaded by the tool)",
                        subject + " is never loaded with this tool: if it loads at all, its "
                                  "instructions are put in the context when a session starts, so "
                                  "one saved during this session is not there until the next "
                                  "session"};
            case SkillMode::Deny: break;
        }
        return {PermissionMode::AlwaysDeny, why,
                tools::model_rule_text(subject, PermissionMode::AlwaysDeny)};
    }

    // A name matching no global skill (a typo, or a skill that is not
    // installed): resolution drops it silently, so the startup check names it.
    // A known skill that failed to load is reported once, at plugin load.
    std::vector<std::string> LintSlices(const nlohmann::json& global_slice,
                                        const nlohmann::json& preset_slice) const override {
        std::vector<std::string> out;
        if (registry_ == nullptr) return out;
        const nlohmann::json& slice = preset_slice.is_null() ? global_slice : preset_slice;
        SkillAccess access;
        try {
            access = ParseSkillAccess(slice, "skills");
        } catch (const std::exception&) {
            return out;  // malformed: BuildLayer reports it as the preset's load error
        }
        for (const auto& [name, mode] : access) {
            (void)mode;
            if (name != "*" && name != kLearnedSelector && !registry_->Find(name)) {
                out.push_back("skill '" + name +
                               "' is not a global skill (a project's skills are found per "
                               "session)");
            }
        }
        return out;
    }

    nlohmann::json DescribeSlice() const override {
        nlohmann::json defaults = nlohmann::json::object();
        for (const auto& [name, mode] : DefaultSkillAccess()) defaults[name] = ModeName(mode);
        return nlohmann::json{
            {"path", "permissions"},
            {"type", "json"},
            {"default", std::move(defaults)},
            {"doc", "Which skills the skill tool may load: {name|\"*\"|\"@learned\": "
                    "allow|ask|deny|preload}, or a list of names (all allow). A preset's "
                    "`plugins:` entry overrides it per name; a project-local preset's may "
                    "only narrow it."},
            {"apply", "restart"}};
    }

    std::string Describe(const void* layer) const override {
        const auto* skills = static_cast<const SkillsLayer*>(layer);
        if (skills == nullptr || skills->access.empty()) return "skills: none";
        std::string out = "skills:";
        for (const auto& [name, mode] : skills->access) {
            out += " " + name + "=" + ModeName(mode);
        }
        // An untrusted preset's entry can clamp differently for a learned
        // skill of that name (the operator's `@learned` is its ceiling then).
        for (const auto& [name, mode] : skills->learned_access) {
            out += " learned:" + name + "=" + ModeName(mode);
        }
        return out;
    }

    // By the names the model passes the skill tool; the `@learned` selector
    // is config syntax, said in words. A preloaded skill is denied to the
    // tool -- its body is already in the prompt -- and says so.
    tools::ModelRules DescribeForModel(const void* layer) const override {
        const auto* skills = static_cast<const SkillsLayer*>(layer);
        if (skills == nullptr || skills->access.empty()) return {};
        tools::ModelRules out;
        out.scope = "`" + std::string(kSkillToolName) + "`, by skill name";
        const auto add = [&out](std::string subject, const std::string& name, SkillMode mode) {
            tools::ModelRuleEntry entry;
            entry.subject = std::move(subject);
            switch (mode) {
                case SkillMode::Allow: entry.mode = PermissionMode::AlwaysAllow; break;
                case SkillMode::Ask: entry.mode = PermissionMode::Ask; break;
                case SkillMode::Preload:
                    entry.mode = PermissionMode::AlwaysDeny;
                    // A class (learned skills, `*`) names no one skill: it
                    // claims nothing of a name that does not exist or failed
                    // to load.
                    entry.note = name == kLearnedSelector || name == "*"
                                     ? "the ones that load are put in the context when a "
                                       "session starts"
                                     : "if it loads, its instructions are put in the context "
                                       "when a session starts";
                    break;
                case SkillMode::Deny: entry.mode = PermissionMode::AlwaysDeny; break;
            }
            out.entries.push_back(std::move(entry));
        };
        for (const auto& [name, mode] : skills->access) {
            add(name == kLearnedSelector ? std::string("learned skills") : "`" + name + "`", name,
                mode);
        }
        // The mode a learned skill of that name gets where it differs (an
        // untrusted preset's entry clamped against the operator's `@learned`).
        for (const auto& [name, mode] : skills->learned_access) {
            add("`" + name + "` (if it is a learned skill)", name, mode);
        }
        return out;
    }

private:
    const SkillRegistry* registry_;
    const plugins::ServiceRegistry* services_;
};

}  // namespace

std::shared_ptr<const tools::PermissionModel> MakeSkillsPermissionModel(
    const SkillRegistry* registry, const plugins::ServiceRegistry* services) {
    return std::make_shared<SkillsPermissionModel>(registry, services);
}

const SkillsLayer* FindSkillsLayer(const tools::PermissionModels& models) {
    for (const auto& bound : models) {
        if (bound.model != nullptr && bound.model->Claims(kSkillToolName)) {
            return static_cast<const SkillsLayer*>(bound.layer.get());
        }
    }
    return nullptr;
}

}  // namespace minimal::skills
