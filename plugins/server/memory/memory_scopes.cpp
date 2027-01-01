#include "memory_scopes.hpp"

#include <stdexcept>
#include <system_error>

#include "memory_runtime.hpp"
#include "minimal/agent/agent_preset.hpp"
#include "minimal/ext/skills/learned_visibility.hpp"

namespace minimal::memory {
namespace {

constexpr const char* kWhere = "plugins: memory: options";

ScopeAccess ParseAccess(const nlohmann::json& value, const std::string& where) {
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (text == "off") return ScopeAccess::kOff;
        if (text == "read") return ScopeAccess::kRead;
        if (text == "read_write") return ScopeAccess::kReadWrite;
    }
    throw std::runtime_error(where + " must be off, read or read_write, got " +
                             value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

class RuntimeLearnedVisibility final : public skills::LearnedVisibility {
public:
    explicit RuntimeLearnedVisibility(std::shared_ptr<MemoryRuntime> runtime)
        : runtime_(std::move(runtime)) {}

    bool Sees(const config::PresetStates& preset_states,
              const std::filesystem::path& skill_md) const override {
        // This plugin's own state only.
        const ScopeRules& rules =
            ScopeRulesOf(config::PresetStateOf(preset_states, kPluginName));
        // Learned skills live in exactly two places (memory_files.hpp): the
        // global skills directory, and a project's. Anything not in the
        // global one is the project's.
        // Compared as canonical paths, which need not exist: a file that
        // cannot be stat'ed is still placed by where it lies.
        Locations where;
        where.config_dir = runtime_->config_dir;
        std::error_code ec;
        const auto dir = std::filesystem::weakly_canonical(skill_md.parent_path().parent_path(), ec);
        std::error_code global_ec;
        const auto global_dir =
            std::filesystem::weakly_canonical(SkillsDir(Scope::kGlobal, where), global_ec);
        const bool global = !ec && !global_ec && !runtime_->config_dir.empty() && dir == global_dir;
        return rules.Reads(global ? Scope::kGlobal : Scope::kProject);
    }

    bool SeesAny(const config::PresetStates& preset_states) const override {
        return ScopeRulesOf(config::PresetStateOf(preset_states, kPluginName)).ReadsAny();
    }

private:
    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

ScopeRules ParseScopeRules(const nlohmann::json* options) {
    ScopeRules rules;
    if (options == nullptr || options->is_null()) return rules;
    if (!options->is_object()) throw std::runtime_error(std::string(kWhere) + " must be a map");
    for (const auto& [key, value] : options->items()) {
        if (key != "scopes") {
            throw std::runtime_error(std::string(kWhere) + ": unknown key '" + key +
                                     "' (known: scopes)");
        }
        const std::string where = std::string(kWhere) + ".scopes";
        if (!value.is_object()) throw std::runtime_error(where + " must be a map");
        for (const auto& [scope, access] : value.items()) {
            if (scope == "global") {
                rules.global = ParseAccess(access, where + ".global");
            } else if (scope == "project") {
                rules.project = ParseAccess(access, where + ".project");
            } else {
                throw std::runtime_error(where + ": unknown scope '" + scope +
                                         "' (known: global, project)");
            }
        }
    }
    return rules;
}

agent::PresetStateBinder MakeScopesBinder() {
    return [](const agent::PresetStateContext& ctx) -> config::PresetState {
        if (ctx.options == nullptr) return nullptr;
        return std::make_shared<const ScopeRules>(ParseScopeRules(ctx.options));
    };
}

const ScopeRules& ScopeRulesOf(const void* preset_state) {
    static const ScopeRules kDefaults;
    return preset_state != nullptr ? *static_cast<const ScopeRules*>(preset_state) : kDefaults;
}

agent::PresetToolDefinitionBuilder MakeScopedDefinitionBuilder(
    llm::ToolDefinition (*definition)(const ScopeRules&)) {
    return [definition](const agent::PresetToolContext& ctx) {
        return definition(ScopeRulesOf(ctx.preset_state));
    };
}

std::shared_ptr<skills::LearnedVisibility> MakeLearnedVisibility(
    std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_shared<RuntimeLearnedVisibility>(std::move(runtime));
}

}  // namespace minimal::memory
