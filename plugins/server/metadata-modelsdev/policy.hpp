#pragma once

// metadata-modelsdev policy: every value here is a judgment call, not a fact
// or a derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::metadata_modelsdev {

// The stored copy is refetched (in the background, answering from the old
// copy meanwhile) once it is this old: models.dev gains models by the day,
// and a window or cap rarely changes after a model ships, so a day keeps new
// models findable without a download per server start.
inline constexpr int kDefaultRefreshHours = 24;

// One download of the whole catalog: several MB from a CDN, seconds on a
// normal link. The first lookup with nothing stored waits for it, so the
// bound is what a slow or dead network costs that lookup at worst.
inline constexpr std::chrono::milliseconds kDefaultFetchTimeout = std::chrono::seconds(30);

// After a failed download with nothing stored, lookups answer nothing
// without trying again for this long: a listing of hundreds of models must
// not wait out the fetch timeout once per model while offline.
inline constexpr std::chrono::seconds kRetryAfterFailure = std::chrono::minutes(10);

// An ambiguity note names this many of the candidates, then counts the rest:
// enough to see which platforms disagree, short enough for one log line.
inline constexpr std::size_t kMaxNotedCandidates = 4;

// And each name it shows at most this many bytes: real ids are tens of
// bytes, and a damaged or hostile document's must not make one log line
// arbitrarily long.
inline constexpr std::size_t kMaxNotedNameBytes = 128;

// The document's size bound. models.dev's api.json is ~7 MiB (Dec 2026),
// near the transport's 8 MiB default for a GET; room for years of growth,
// orders below anything that could exhaust memory.
inline constexpr std::size_t kMaxCatalogBytes = 64 * common::kMiB;

// The stored copy's read bound: the translated index is a fraction of the
// document (~1.3 MB of ~7.5, Dec 2026), so the document's own bound is
// ample, and a damaged file past it is downloaded again, not read.
inline constexpr std::size_t kMaxStoredCatalogBytes = kMaxCatalogBytes;

}  // namespace minimal::metadata_modelsdev
