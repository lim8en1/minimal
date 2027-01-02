#pragma once

// compaction-structured policy: every value here is a judgment call, not a
// fact or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

namespace minimal::compaction_structured {

// A prompt file's frontmatter, lowered from YAML to JSON: a schema is a few
// dozen nodes, a few levels deep. The bounds stop a YAML alias repeated into
// an exponential tree, not a real schema.
inline constexpr std::size_t kMaxFrontmatterValues = 10000;
inline constexpr int kMaxFrontmatterDepth = 32;

// Schema violations quoted in the log line of a summary call that did not
// match its schema: enough to see what the model got wrong.
inline constexpr std::size_t kMaxLoggedViolations = 5;

}  // namespace minimal::compaction_structured
