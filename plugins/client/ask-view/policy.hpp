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

}  // namespace minimal::ask_view
