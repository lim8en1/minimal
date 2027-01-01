#pragma once

// What the plugin that writes learned skills (memory) answers about them per
// preset: does a session on this preset see this learned skill at all?
//
// A preset may restrict the writer's scopes (the `scopes` in its options
// for memory): a learned skill in a scope the preset does not read is no more
// the session's than a fact there. The skills plugin leaves it out of the
// preset's listing and preloads, and its tool refuses to load it as it
// refuses a name no skill has. The writer owns its scopes and where they
// live; the skills plugin owns the listing and the tool. The writer Provides a
// LearnedVisibility as kLearnedVisibilityServiceName from
// minimal_plugin_register_services, and the skills plugin Finds it lazily.
// Absent (memory disabled): every learned skill is seen.
//
// The question is answered from the writer's prepared state for the preset
// (config/preset_state.hpp), which its binder made of its options when the
// preset resolved: the caller hands the preset's whole PresetStates
// (AgentPreset::plugin_states, ToolContext::preset_states) and the writer
// picks out its own. The caller never reads the writer's options or state.
//
// Abstract and header-only (docs/EXTENSIBILITY.md §2.2): the object lives in
// the writer's .so, reached only through virtual calls. Thread-safe.
//
// Asked of every learned skill, and of every skill that failed to load where
// learned skills are written (SkillMeta::learned_root): its frontmatter
// could not say whether it is one, and a load error must not name a skill
// the preset does not see.

#include <filesystem>
#include <string_view>

#include "minimal/config/preset_state.hpp"

namespace minimal::skills {

inline constexpr std::string_view kLearnedVisibilityServiceName = "memory.learned_visibility";

class LearnedVisibility {
public:
    // Whether a session on a preset whose plugin states are `preset_states`
    // sees the learned skill whose SKILL.md is `skill_md`. The writer reads
    // its own state only. True for a skill the writer does not place in any
    // scope of its own.
    virtual bool Sees(const config::PresetStates& preset_states,
                      const std::filesystem::path& skill_md) const = 0;

    // Whether a session on that preset sees any learned skill at all -- the
    // writer reads some scope of its own there. False: no learned skill, saved
    // before or during the session, is the session's, so the skill tool
    // speaks of none.
    virtual bool SeesAny(const config::PresetStates& preset_states) const = 0;

protected:
    ~LearnedVisibility() = default;
};

}  // namespace minimal::skills
