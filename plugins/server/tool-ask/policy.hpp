#pragma once

// tool-ask policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::tool_ask {

// One ask call: a few questions, a few options each -- a decision, not a
// survey. Past these the model is asked to narrow it down.
inline constexpr std::size_t kMaxQuestions = 4;
inline constexpr std::size_t kMaxOptions = 5;

// Caps on the model-authored strings, in characters (code points): the
// schema promises characters, and a byte cap rejected a 15-character CJK
// header as "longer than 40 characters". The header renders as a title and
// labels come back verbatim as answer keys, so both stay short; the question
// and descriptions wrap and only need a bound.
inline constexpr std::size_t kMaxHeaderChars = 40;
inline constexpr std::size_t kMaxQuestionChars = 1000;
inline constexpr std::size_t kMaxLabelChars = 200;
inline constexpr std::size_t kMaxDescriptionChars = 500;
// How much of the question, in characters, stands in for a missing header in
// the result: enough to tell the questions apart, short enough for one line.
inline constexpr std::size_t kMaxQuestionEchoChars = 60;

}  // namespace minimal::tool_ask
