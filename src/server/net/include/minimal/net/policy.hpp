#pragma once

// net policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::net {

// A buffered Post() body (a completion): orders of magnitude above any
// legitimate completion, orders below anything that could exhaust memory when
// a proxy streams an endless or mislabelled body.
inline constexpr std::size_t kMaxPostBodyBytes = 64 * common::kMiB;

// A buffered GET body (model catalogs, rate tables): catalogs are hundreds of
// KiB at most.
inline constexpr std::size_t kMaxResponseBodyBytes = 8 * common::kMiB;

// The early Content-Length abort's allowance for a compressed body: the
// header counts WIRE bytes, the cap decoded ones, and an incompressible body
// grows by its codec's framing (deflate: 5 bytes per stored 64 KiB block plus
// an 18-byte gzip wrapper; br and zstd less). A 1/1024 share of the cap plus a
// KiB covers each with room; the decoded count in the write callback stays
// the authority either way.
inline constexpr std::size_t kEncodedFramingShare = 1024;
inline constexpr std::size_t kEncodedFramingFloorBytes = common::kKiB;

// Response headers: status, content type, request ids, rate-limit buckets --
// kilobytes; past this a response is malformed.
inline constexpr std::size_t kMaxHeaderBytes = 64 * common::kKiB;

// One SSE line or frame still being assembled. Deltas are small JSON objects;
// past this the stream is broken (no newline, or a frame that never ends) and
// fails instead of growing until the idle timeout.
inline constexpr std::size_t kMaxSsePendingBytes = common::kMiB;

// curl's own account of a failed transfer (CURLOPT_ERRORBUFFER) as it goes
// into an HttpError message: one line of a log or a status bar. curl writes
// at most CURL_ERROR_SIZE (256) bytes today; the cap is ours so a curl that
// grows that buffer cannot grow our messages.
inline constexpr std::size_t kMaxCurlErrorDetailBytes = 256;

}  // namespace minimal::net
