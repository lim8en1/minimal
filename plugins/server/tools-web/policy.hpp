#pragma once

// tools-web policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::tools_web {

// --- plugins.json tools-web.config defaults ------------------------------------------

// web_fetch: a page over a slow link fits; a dead host is reported in seconds.
// Redirects followed: a canonicalization hop or two and a login bounce, not a
// loop.
inline constexpr std::chrono::milliseconds kDefaultFetchTimeout = std::chrono::seconds(15);
inline constexpr int kDefaultFetchMaxRedirects = 5;
// Text returned to the model: a long article by default (~16-32k tokens); a
// model-supplied max_bytes is clamped to the ceiling, which is still a fair
// share of a context window. The overflow spills to a file the read tool
// pages through.
inline constexpr int kDefaultFetchDefaultMaxBytes = 64 * static_cast<int>(common::kKiB);
inline constexpr int kDefaultFetchMaxBytes = 256 * static_cast<int>(common::kKiB);

// web_search: results shown by default and at most, and the API's budget.
inline constexpr int kDefaultSearchDefaultMaxResults = 5;
inline constexpr int kDefaultSearchMaxResults = 20;
inline constexpr std::chrono::milliseconds kDefaultSearchTimeout = std::chrono::seconds(10);

// The longest text a search backend puts in front of the model on its own
// account (an error message, the degraded note): a status, a code, a few
// engine names fit; a backend echoing a body does not.
inline constexpr std::size_t kMaxBackendTextBytes = 512;

// A search result's title and snippet, each: a headline and a few sentences
// of summary fit; a remote page stuffing its own text into the context does
// not. A URL is not cut (a cut one leads nowhere): a row with a longer one is
// dropped, as any real link fits.
inline constexpr std::size_t kMaxSearchRowTextBytes = 1 * common::kKiB;
inline constexpr std::size_t kMaxSearchUrlBytes = 4 * common::kKiB;
// The search API's whole answer: twenty results' JSON with room to spare,
// far below the transport's own default cap.
inline constexpr std::size_t kMaxSearchResponseBytes = 2 * common::kMiB;

}  // namespace minimal::tools_web
