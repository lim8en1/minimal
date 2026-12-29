#pragma once

// metadata-huggingface policy: every value here is a judgment call, not a
// fact or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::metadata_huggingface {

// A stored answer is checked against Hugging Face again once it is this old
// (a conditional request: an unchanged repository costs a 304). A model's
// chat template rarely changes after release, and every check is a request
// per model, so a week.
inline constexpr int kDefaultRefreshHours = 24 * 7;

// One request to the Hugging Face API: a few KB of JSON. A listing's lookups
// run one after another, so this bounds what a dead network costs the first
// one; the failure back-off spares the rest.
inline constexpr std::chrono::milliseconds kDefaultFetchTimeout = std::chrono::seconds(10);

// After a failed request, lookups that would need the network answer from
// what is stored (or nothing) for this long: a listing of tens of models must
// not wait out the timeout once per model while offline or rate-limited.
inline constexpr std::chrono::seconds kRetryAfterFailure = std::chrono::minutes(10);

// Results one search asks for, most downloaded first. The upstream repository
// is nearly always among the first few; the rest is room for the quantized
// copies and fine-tunes that share its name and can outrank it.
inline constexpr int kSearchResults = 100;

// One response's size bound: a search page of kSearchResults is ~50 KB, a
// repository's config with its chat template ~20 KB. Far above both, far
// below anything that could exhaust memory.
inline constexpr std::size_t kMaxResponseBytes = 4 * common::kMiB;

// The largest chat template read for facts. Real ones are tens of KB; a
// response near kMaxResponseBytes of tiny tokens would lex into millions of
// strings, so a template past this tells nothing (no facts) instead.
inline constexpr std::size_t kMaxTemplateBytes = 256 * common::kKiB;

// Answers kept in the stored file. Each is a few hundred bytes; a server
// sees tens of local models, so this is years of model churn. Past it the
// oldest are dropped.
inline constexpr std::size_t kMaxStoredAnswers = 1024;

// The stored file's read bound: kMaxStoredAnswers of them with room to
// spare; a damaged file past it is discarded, not read.
inline constexpr std::size_t kMaxStoreBytes = 4 * common::kMiB;

// The longest model name looked up: Hugging Face caps a repository name at
// 96 characters, so a longer hint can match nothing.
inline constexpr std::size_t kMaxNameBytes = 96;

// The longest artifact hint read at all: such a name plus its quantization
// labels, with room to spare. A longer one cannot reduce to a repository
// name, and the name matching is not run over it.
inline constexpr std::size_t kMaxArtifactBytes = 256;

}  // namespace minimal::metadata_huggingface
