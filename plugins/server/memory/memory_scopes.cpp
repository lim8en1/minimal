#include "memory_scopes.hpp"

#include <stdexcept>
#include <system_error>

#include "memory_runtime.hpp"
#include "minimal/agent/agent_preset.hpp"
#include "minimal/ext/skills/learned_visibility.hpp"

namespace minimal::memory {
namespace {

constexpr const char* kWhere = "tool_config.memory";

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

    bool Sees(const nlohmann::json& preset_tool_config,
              const std::filesystem::path& skill_md) const override {
        ScopeRules rules;
        try {
            rules = ScopeRulesOf(preset_tool_config);
        } catch (const std::exception&) {
            // A malformed slice fails the preset's resolve (the memory
            // tools' builders); this answer is never what a session sees.
            return true;
        }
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

private:
    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

ScopeRules ParseScopeRules(const nlohmann::json* slice) {
    ScopeRules rules;
    if (slice == nullptr || slice->is_null()) return rules;
    if (!slice->is_object()) throw std::runtime_error(std::string(kWhere) + " must be a map");
    for (const auto& [key, value] : slice->items()) {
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

ScopeRules ScopeRulesOf(const nlohmann::json& tool_config) {
    if (!tool_config.is_object()) return {};
    const auto it = tool_config.find(kConfigNamespace);
    return it == tool_config.end() ? ScopeRules{} : ParseScopeRules(&it.value());
}

agent::PresetToolDefinitionBuilder MakeScopedDefinitionBuilder(
    llm::ToolDefinition (*definition)(const ScopeRules&)) {
    return [definition](const agent::PresetToolContext& ctx) {
        try {
            return definition(ScopeRulesOf(ctx.preset.tool_config));
        } catch (const std::exception& error) {
            throw std::runtime_error("agent preset '" + ctx.preset_key + "': " + error.what());
        }
    };
}

std::shared_ptr<skills::LearnedVisibility> MakeLearnedVisibility(
    std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_shared<RuntimeLearnedVisibility>(std::move(runtime));
}

}  // namespace minimal::memory
