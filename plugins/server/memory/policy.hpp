#pragma once

// memory policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::memory {

// --- plugins.d/memory.json defaults ---------------------------------------------------

// What memory may spend in every session's context, in estimated tokens:
// pinned bodies plus one line per other entry. About three dozen one-line
// facts and a few pinned rules -- enough to carry a project's lessons, small
// next to any context window, and small enough that a full budget forces a
// choice instead of a pile.
inline constexpr int kDefaultBudgetTokens = 3000;
// One entry's body: a fact's detail or a skill's steps. Unpinned bodies are
// read on demand, so this bounds a read, not the budget; a workflow longer
// than this is a document, not a skill.
inline constexpr int kDefaultMaxBodyBytes = 16 * static_cast<int>(common::kKiB);

// Floors below which a setting is degenerate, not a tuning choice.
inline constexpr int kMinBudgetTokens = 100;    // a pinned rule or a few lines
inline constexpr int kMinBodyBytes = 256;       // a body with room for a sentence
// The ceiling: an entry file is read back under the config-file read cap
// (common::kMaxConfigFileBytes, 1 MiB), so a body near it would save and then
// never load. Half of it leaves the frontmatter all the room it needs.
inline constexpr int kMaxBodyBytes = 512 * static_cast<int>(common::kKiB);

// --- entries -------------------------------------------------------------------------------

// A name is an id the model types (memory_read, the skill tool) and a file
// name: short kebab-case.
inline constexpr std::size_t kMaxNameChars = 64;
// A description is one line in every session's context and in the skill
// listing: a sentence, not a paragraph.
inline constexpr std::size_t kMaxDescriptionChars = 200;
// The memory view's one-line body preview.
inline constexpr std::size_t kPreviewChars = 120;
// Over-budget errors list the costliest entries; past this the model has its
// candidates and the rest is noise.
inline constexpr std::size_t kOverBudgetListed = 15;
// Entries a scan reads per directory (facts, skills; per scope), the first by
// name: every session start and memory call reads them all, and a budget
// that holds a few hundred lines needs no more. The rest are counted as not
// loaded.
inline constexpr std::size_t kMaxEntriesScanned = 512;

// The bytes-per-token ratio the memory budget is sized in: a convenience
// heuristic for a budget the operator sets in tokens, not a count of what any
// model sees (that is the session's token counter's).
inline constexpr std::size_t kBytesPerToken = 4;

}  // namespace minimal::memory
