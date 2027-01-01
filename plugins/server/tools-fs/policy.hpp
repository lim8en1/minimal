#pragma once

// tools-fs policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::tools_fs {

// read: lines per call without a limit, the hard ceiling on any window, and
// the cut for one long line. A screenful of a large file many times over,
// while a minified bundle or a log cannot flood the context in one call.
inline constexpr int kDefaultReadLimitLines = 2000;
inline constexpr int kDefaultReadMaxLines = 2000;
inline constexpr int kDefaultReadMaxLineLength = 2000;
// ...and the bytes of one read, whatever the line limits allow: ~16-32k
// tokens of dense text, so ordinary source reads are untouched while a
// minified bundle or a log of long lines pages instead of flooding the context.
inline constexpr std::int64_t kDefaultReadMaxBytes = 64 * static_cast<std::int64_t>(common::kKiB);

// edit: the largest file edited in place. Source files are far smaller; a
// file past this is generated or data, and a string replace over it is a
// mistake waiting to be written back.
inline constexpr std::int64_t kDefaultEditMaxFileBytes = 5 * static_cast<std::int64_t>(common::kMiB);

// The diff shown after an edit: the alignment search gives up past this
// distance (Myers keeps about D^2 ints, a few MB here, and a change that large
// is not reviewable as a diff anyway), and past these caps the diff has no
// hunks at all (the result still says how many occurrences were replaced).
inline constexpr int kMaxDiffEditDistance = 1000;
inline constexpr std::size_t kMaxDiffHunkLines = 2000;
// ...and by bytes: 2000 lines of source are ~100 KB, while one line of a
// minified file can be megabytes, shown twice.
inline constexpr std::size_t kMaxDiffHunkBytes = 256 * common::kKiB;
// The changed span (first change to last, with context) split into lines:
// past this a diff is not reviewed line by line, and splitting a 5 MiB file
// of one-byte lines cost ~120 MB per side before any cap applied.
inline constexpr std::size_t kMaxDiffRegionLines = 200000;

// The permission prompt's preview of a write or edit: enough to judge the
// change at a glance inside a modal, not a review of a whole file.
inline constexpr std::size_t kPermissionPreviewMaxLines = 40;
// ...and bytes: 40 lines of ordinary code, while one minified line of
// megabytes is cut rather than copied into the modal whole.
inline constexpr std::size_t kPermissionPreviewMaxBytes = 8 * common::kKiB;

}  // namespace minimal::tools_fs
