#pragma once

// Run groups (session::GroupRecord): how a group is named, found and created
// on behalf of a request. Shared by session creation (`--group` on a new
// session) and the group RPCs, so a reference means the same thing on both.
//
// A group's identity inside the server is its ULID; its PUBLIC name is a
// slug unique within its home project. A reference is one of
//   <ULID>              the group, wherever its home is;
//   <name>              the group of that name in the caller's project;
//   <name>@<path>       the group of that name homed at <path>;
// and, where a session may create one, new:<name>[@<path>] (a fresh group,
// suffixed on collision; an empty name is generated).

#include <optional>
#include <string>
#include <string_view>

#include "minimal/session/session_database.hpp"

namespace minimal::agent {

// [a-z0-9][a-z0-9._-]*, at most session::kGroupNameMaxChars. Invalid
// characters are refused, never rewritten: the name is what later calls
// pass back.
bool IsValidGroupName(std::string_view name);

// A user's display title for a group, trimmed of surrounding whitespace, or
// nullopt with `error` set: a control character (a title is shown in one
// list row) or more than session::kGroupTitleMaxChars code points. "" is a
// valid title -- it clears one.
std::optional<std::string> NormalizeGroupTitle(std::string_view title, std::string& error);

// "name" when the group's home is `current_project`, "name@home" otherwise
// -- the form a reader in `current_project` can pass back.
std::string QualifiedGroupName(const session::GroupRecord& group,
                               const std::string& current_project);

// The reference's group, or nullopt with `error` set to an actionable
// message ("no group 'x' in /p", "'Bad' is not a group name ..."). A `new:`
// reference is an error here (it creates; see CreateGroupFromSpec). Store
// failures throw.
std::optional<session::GroupRecord> ResolveGroupRef(const session::SessionDatabase& db,
                                                    std::string_view ref,
                                                    const std::string& current_project,
                                                    std::string& error);

// True for a `new:` reference.
bool IsNewGroupSpec(std::string_view ref);

// Creates the group a `new:<name>[@<path>]` reference asks for, homed at
// <path> or `current_project`. An empty name becomes `<fallback>-<date>`
// (the tool, else the first session's preset). nullopt with `error` for a
// malformed reference.
std::optional<session::GroupRecord> CreateGroupFromSpec(session::SessionDatabase& db,
                                                        std::string_view ref,
                                                        const std::string& current_project,
                                                        const std::string& fallback_name,
                                                        session::NewGroup base,
                                                        std::string& error,
                                                        bool* created = nullptr);

// The form a group's home path is stored and compared in: absolute and
// lexically normal, like a session's project_root (which the client sends
// already resolved). "" for a relative path.
std::string CanonicalProjectPath(std::string_view path);

}  // namespace minimal::agent
