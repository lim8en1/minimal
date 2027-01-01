#pragma once

// What the skills plugin answers about skill NAMES, for a plugin that writes
// skills of its own (memory's learned skills): is this name already a skill
// in any root or scope a session would read?
//
// The skills plugin owns the roots (the config dir's skills/, a trusted
// project's own and its Claude- and agent-compatible directories) and the
// shadowing rules between them; a writer that re-derived them would drift.
// It Provides a SkillNames as kSkillNamesServiceName from
// minimal_plugin_register_services; a consumer builds with
// `minimal_add_plugin(... USES skills)` and Finds it lazily. Absent (skills
// disabled), no skill loads anyway.
//
// Abstract and header-only (docs/EXTENSIBILITY.md §2.2): the object lives in
// the skills .so, reached only through virtual calls. Thread-safe.

#include <filesystem>
#include <optional>
#include <string_view>

#include "minimal/config/preset_state.hpp"

namespace minimal::skills {

inline constexpr std::string_view kSkillNamesServiceName = "skills.names";

class SkillNames {
public:
    // The SKILL.md that a skill named `name` resolves to for a session rooted
    // at `project_root` (empty: the global skills alone) -- the nearest
    // declaration, a project's shadowing a global one -- or nullopt when no
    // root declares it. A declaration that fails to load counts: the name is
    // still taken, and the path is where its SKILL.md would be -- a value
    // means "taken" even when no file exists there (a stray file or a
    // directory without SKILL.md in a skill root).
    //
    // As a session on a preset whose plugin states are `preset_states` sees
    // it (null: every skill is seen): a declaration the writer says that
    // preset does not see (learned_visibility.hpp) is none, so the answer
    // says nothing of a scope the preset does not read.
    virtual std::optional<std::filesystem::path> Find(
        const std::filesystem::path& project_root, std::string_view name,
        const config::PresetStates* preset_states) const = 0;

protected:
    ~SkillNames() = default;
};

}  // namespace minimal::skills
