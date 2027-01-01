#pragma once

// The server's local time, as the scheduler shows and reads it: "YYYY-MM-DD
// HH:MM", minute resolution -- what a cron expression and a person both mean
// by a time. Local, because "at 9" means 9 where the machine is; the time
// zone is the process's own (TZ), as for every other local time it prints.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace minimal::scheduler {

// "2026-12-31 14:05" for a Unix-epoch millisecond timestamp; "(an unknown
// time)" for one the C library cannot place.
std::string FormatLocalMinute(std::int64_t unix_ms);

// The Unix-epoch milliseconds of a local "YYYY-MM-DD HH:MM" (a 'T' between
// the date and the time is taken too). nullopt, with `error` set, for any
// other shape or a date that does not exist (February 30). A local time a
// daylight-saving jump skips resolves as the C library resolves it (moved by
// the jump: 02:30 on a one-hour spring-forward night is 03:30); one a
// fall-back night repeats is whichever of its
// two moments the C library picks, and prints the same either way.
std::optional<std::int64_t> ParseLocalMinute(std::string_view text, std::string& error);

}  // namespace minimal::scheduler
