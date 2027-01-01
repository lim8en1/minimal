#pragma once

// Project context files -- AGENTS.md, CLAUDE.md -- read from a session's
// project_root and appended to its system prompt. One file wins: the first
// candidate found in the search order (settings_config.hpp, ProjectContextSettings)
// is loaded whole and the search stops.
//
// Like SkillRegistry, the loader never throws and treats absence as the normal
// state -- most project directories have neither file. The one failure worth
// distinguishing is "a candidate exists but could not be read", which is
// surfaced through the optional error out-param rather than silently folded
// into "not found".

#include <filesystem>
#include <optional>
#include <string>

#include <cstdint>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/context_contributor.hpp"
#include "minimal/config/project_trust.hpp"
#include "policy.hpp"

namespace minimal::project_context {

// Project context files (AGENTS.md, CLAUDE.md): read once per session from the
// session's project_root -- at creation, resume, and subagent spawn -- and
// appended to the system prompt. This is a SESSION property, not a preset one:
// a mid-session /agent re-resolves the preset and must not drop the project's
// instructions (see AgentLoop::BuildChatRequest).
//
// `files` is tried in order WITHIN each directory. With search_ancestors the
// search also walks upward from project_root, nearest directory first -- so a
// CLAUDE.md sitting IN the project beats an AGENTS.md three levels up, because
// closer instructions are more specific. Walking stops at the filesystem root,
// which makes a ~/AGENTS.md a global fallback; that is a feature, not an
// accident to fence off. max_bytes == 0 means unlimited. A symlinked file
// that resolves outside the directory it was found in is ignored.
struct ProjectContextSettings {
    std::vector<std::string> files = {"AGENTS.md", "CLAUDE.md"};
    std::int64_t max_bytes = kDefaultMaxBytes;
    bool search_ancestors = false;
};

// The context contributor: this project's instructions section, at priority
// 0 (ahead of every other context section), sized by settings.max_bytes.
// The file is the repository author's text, so it loads only where `trust`
// allows the session's project root (project_local.mode) -- like the
// project's presets, skills and commands. A null `trust` (no host service)
// loads unconditionally.
std::shared_ptr<agent::ContextContributor> MakeProjectContextContributor(
    ProjectContextSettings settings, const config::ProjectTrustQuery* trust);

// The plugin's plugins.json `config`: {"files": [...], "max_bytes": N,
// "search_ancestors": bool}; every key optional. Throws on a bad value.
ProjectContextSettings ParseProjectContextSettings(const nlohmann::json& config);


struct ProjectContext {
    // Verbatim file text, truncated to ProjectContextSettings::max_bytes when
    // that is set and the file is larger.
    std::string body;
    std::filesystem::path source_path;
    // The winning file NAME ("AGENTS.md") -- what the truncation marker names.
    std::string file_name;
    // The file relative to the project root ("AGENTS.md", or "../AGENTS.md"
    // when search_ancestors found it higher up) -- what the header names, so
    // the model is not told a parent directory's file is the project's own.
    std::string relative_path;
    bool truncated = false;
    // Valid when truncated: the file's size before truncation, for the
    // marker; 0 when it could not be read (the marker then gives no total).
    std::uintmax_t total_bytes = 0;
};

// nullopt means nothing was loaded: disabled, no candidate file present, or
// every candidate empty. A found-but-unreadable file sets *error (when given)
// and returns nullopt, so the caller can log a reason instead of leaving the
// operator to wonder why instructions they wrote were ignored.
std::optional<ProjectContext> LoadProjectContext(const std::filesystem::path& project_root,
                                                 const ProjectContextSettings& settings,
                                                 std::string* error = nullptr);

// The context section for a loaded file: titled as the project's
// instructions, its source the file's path relative to the project root
// (relative_path), its body the file's text with a marker when it was cut.
// Core frames it. An empty body gives an all-empty section, which contributes
// nothing -- unless the file was cut inside its first character: then the
// section is the truncation marker alone.
agent::ContextSection ProjectContextSection(const ProjectContext& context);

}  // namespace minimal::project_context
