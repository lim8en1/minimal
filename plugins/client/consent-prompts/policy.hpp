#pragma once

// consent-prompts policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::client::consent_prompts {

// The confirm modal is narrower than the kit's default: a short question and
// a row of answers read better without a wide empty frame.
inline constexpr int kConfirmModalMaxWidth = 72;

// A member named nothing yet is labelled by the start of its id: enough to
// tell two apart in one unit, short enough for the origin line.
inline constexpr std::size_t kOriginIdChars = 8;
// Another member's question names it by its title, cut here: a launch's
// title is its task, and the badge must leave the tool's name in view on an
// 80-column modal. Its place lists each session above it, cut shorter.
inline constexpr std::size_t kOriginTitleColumns = 32;
inline constexpr std::size_t kOriginCrumbColumns = 24;

// The batched list shows the item under the cursor's preview this far; the
// whole of it is in the item's own prompt (open). Long enough for a short
// edit, short enough that several items stay on one screen.
inline constexpr std::size_t kBatchPreviewLines = 6;
// ... and this many bytes of it: about those six lines' worth on an
// 80-column modal, so a single long line cannot take the screen instead.
inline constexpr std::size_t kBatchPreviewBytes = 480;

// THE TYPING GUARD: a prompt that appears while the user is typing takes
// their keys as typing (never as answers) until the keys stop this long; one
// that appears while they are not takes its keys at once. Longer than the
// pause between two words of a sentence, short enough that a user who
// stopped to read is not kept waiting. config: typing_guard_ms (0: no guard).
inline constexpr std::chrono::milliseconds kDefaultTypingGuard{600};
// Its ceiling: past a few seconds a prompt that ignores its keys reads as
// hung, and nobody pauses that long mid-sentence.
inline constexpr std::chrono::milliseconds kMaxTypingGuard{5000};

}  // namespace minimal::client::consent_prompts
