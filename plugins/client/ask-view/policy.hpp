#pragma once

// ask-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::ask_view {

// The "Type your own answer" field grows with its text up to this many
// rows, then scrolls: room to read a pasted JSON block without pushing the
// rest of the questions (and the hints) off the modal.
inline constexpr std::size_t kAnswerMaxRows = 8;
// The review list shows this many lines of a multi-line typed answer, then
// how many more there are: one long paste must not bury the other answers.
inline constexpr std::size_t kReviewAnswerMaxLines = 4;
// A member named nothing yet is labelled in the origin's place line by the
// start of its id: enough to tell two apart in one unit, short enough for
// the line.
inline constexpr std::size_t kOriginIdChars = 8;
// The origin line names the member by its title, cut here (a launch's title
// is its task); its place lists each session above it, cut shorter.
inline constexpr std::size_t kOriginTitleColumns = 32;
inline constexpr std::size_t kOriginCrumbColumns = 24;

}  // namespace minimal::ask_view
