#pragma once

// common/ JSON Schema policy: every value here is a judgment call, not a fact
// or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants". Apart from policy.hpp because an SDK header defaults a
// bound to one (json_schema.hpp's FormatViolations).

#include <cstddef>

namespace minimal::common {

// Violations listed back to whoever must fix the value (a model's rejected
// tool call, a client's rejected input). Enough to fix a whole object in one
// retry; past it a count stands in, so a wildly wrong value cannot flood the
// context.
inline constexpr std::size_t kMaxReportedViolations = 20;

// Meta-schema violations quoted when a schema is not a valid one: the
// operator fixes a typo, and the first few name it.
inline constexpr std::size_t kMaxReportedSchemaErrors = 5;

// Compiled schemas one SchemaCache keeps: far more than the schemas one
// server uses at once, so only churn (edited presets) ever reaches it.
inline constexpr std::size_t kMaxCachedSchemas = 256;

}  // namespace minimal::common
