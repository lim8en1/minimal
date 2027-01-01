#pragma once

// What the plugin that writes learned skills (memory) answers about them per
// preset: does a session on this preset see this learned skill at all?
//
// A preset may restrict the writer's scopes (the `scopes` in its options
// for memory): a learned skill in a scope the preset does not read is no more
// the session's than a fact there, so the skill tool leaves it out of the
// preset's listing and preloads. The writer owns its scopes and where they
// live; the skills plugin owns the listing. The writer Provides a
// LearnedVisibility as kLearnedVisibilityServiceName from
// minimal_plugin_register_services, and the skills plugin Finds it lazily.
// Absent (memory disabled): every learned skill is seen, as before.
//
// Abstract and header-only (docs/EXTENSIBILITY.md §2.2): the object lives in
// the writer's .so, reached only through virtual calls. Thread-safe.

#include <filesystem>
#include <string_view>

#include "minimal/config/preset_plugins.hpp"

namespace minimal::skills {

inline constexpr std::string_view kLearnedVisibilityServiceName = "memory.learned_visibility";

class LearnedVisibility {
public:
    // Whether a session on a preset whose plugins map is `preset_plugins`
    // (AgentPreset::plugins) sees the learned skill whose SKILL.md is
    // `skill_md`. The writer reads its own entry only. True for a skill the
    // writer does not place in any scope of its own.
    virtual bool Sees(const config::PresetPlugins& preset_plugins,
                      const std::filesystem::path& skill_md) const = 0;

protected:
    ~LearnedVisibility() = default;
};

}  // namespace minimal::skills
