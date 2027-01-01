#pragma once

// ask-view policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::ask_view {

// The "Type your own answer" field grows with its text up to this many
// rows, then scrolls: room to read a pasted JSON block without pushing the
// rest of the questions (and the hints) off the modal.
inline constexpr std::size_t kAnswerMaxRows = 8;
// The review list shows this many lines of a multi-line typed answer, then
// how many more there are: one long paste must not bury the other answers.
inline constexpr std::size_t kReviewAnswerMaxLines = 4;
// A typed answer holds at most this many bytes; typing and pasting past it
// add nothing. The server reads a reply over its own bound (256 KiB, the
// whole JSON) as a dismissal. The bundled tool-ask caps what it asks (four
// questions, five short labels each -- its own policy, enforced where the
// model's call is checked, not re-checked here): that many answers this
// full, even with every byte escaped twice over, stay well under the bound
// -- and a frame never lays out a buffer the size of a log file.
inline constexpr std::size_t kAnswerMaxBytes = 16 * common::kKiB;
// The transcript row shows this many lines of a multi-line typed answer,
// then how many more there are: the row is rebuilt and laid out with the
// chat, and the answer itself already went to the model.
inline constexpr std::size_t kDisplayAnswerMaxLines = 40;
// ... and each of those lines this many bytes: an answer typed without line
// breaks is one line, which would otherwise wrap into hundreds of rows.
inline constexpr std::size_t kDisplayLineMaxBytes = 2 * common::kKiB;
// The collapsed transcript row is one line: its summary is cut here (the
// row clips it to the terminal anyway; this keeps the cut cheap).
inline constexpr std::size_t kDisplaySummaryColumns = 200;
// ... and its question before that, so the answer after it still shows on an
// ordinary terminal: most of a row, not the whole of a long question.
inline constexpr std::size_t kDisplaySummaryQuestionColumns = 48;
// A member named nothing yet is labelled in the origin's place line by the
// start of its id: enough to tell two apart in one unit, short enough for
// the line.
inline constexpr std::size_t kOriginIdChars = 8;
// The origin line names the member by its title, cut here (a launch's title
// is its task); its place lists each session above it, cut shorter.
inline constexpr std::size_t kOriginTitleColumns = 32;
inline constexpr std::size_t kOriginCrumbColumns = 24;

}  // namespace minimal::ask_view
