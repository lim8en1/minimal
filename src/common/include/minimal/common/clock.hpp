#pragma once

#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>

namespace minimal::common {

// Wall-clock milliseconds since the Unix epoch: the timestamp unit every
// persisted record (sessions, plugin storage, memory, ULIDs) uses.
inline std::int64_t NowMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// Whole seconds in a millisecond count (truncating toward zero), and back.
// For int64 fields and config keys that carry a duration in one unit or the
// other; a value that is already a std::chrono duration just converts.
constexpr std::int64_t MillisToSeconds(std::int64_t ms) {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::milliseconds(ms))
        .count();
}
// Saturating at the int64 range: the multiply overflowed (UB) for a second
// count past it, and a wrapped value could turn "forever" into a negative
// deadline.
constexpr std::int64_t SecondsToMillis(std::int64_t seconds) {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if (seconds > MillisToSeconds(kMax)) return kMax;
    if (seconds < MillisToSeconds(kMin)) return kMin;
    return std::chrono::milliseconds(std::chrono::seconds(seconds)).count();
}

// The longest wait a configured timeout may ask for: `steady_clock::now() +
// timeout` must not overflow the clock's representation. Half the clock's
// range, because now() (time since boot) is far below the other half -- in
// practice centuries, so this rejects only values no one means.
inline constexpr std::chrono::milliseconds kMaxDeadline =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration::max() /
                                                          2);

// A Unix-epoch millisecond timestamp (NowMillis' unit) as a time_t, for
// gmtime_r/localtime_r. Divided down to seconds directly, never through
// system_clock::duration: scaling milliseconds UP to its (micro- or nano-
// second) ticks overflows for a value past a few centuries, and the
// timestamps come from persisted records, where a corrupt one is possible.
inline std::time_t UnixMillisToTimeT(std::int64_t ms) {
    return static_cast<std::time_t>(MillisToSeconds(ms));
}

}  // namespace minimal::common
