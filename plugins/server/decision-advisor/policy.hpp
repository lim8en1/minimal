#pragma once

// decision-advisor policy: every value here is a judgment call, not a fact or
// a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>
#include <string_view>

namespace minimal::decision_advisor {

// How much of a judge's error body an abstain reason quotes: enough to see
// what went wrong in a log line.
inline constexpr std::size_t kMaxErrorDetailBytes = 200;

// What ends a quoted error that was cut, inside kMaxErrorDetailBytes.
inline constexpr std::string_view kEllipsis = "...";

// What stands in for the api key where a server's error text echoed it.
inline constexpr std::string_view kMaskedKey = "***";

// How much of one string of a tool's input the state carries (a write's
// content, a long command or script). The state is paid once per request,
// and the whole prompt must fit the server's batch; a call whose input was
// cut is never auto-allowed (the model did not see all of it), so this
// trades prompt size against how many long calls reach a person. ~250
// tokens: a typical command or short script fits whole.
inline constexpr std::size_t kMaxStateStringBytes = 1000;

// How many served model ids the config check names when the configured one
// is missing: enough to spot a near-miss, short enough to read.
inline constexpr std::size_t kServedModelsShown = 6;

}  // namespace minimal::decision_advisor
