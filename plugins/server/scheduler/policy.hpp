#pragma once

// scheduler policy: judgment calls, each saying why. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace minimal::scheduler {

// Schedules one session may hold at once. Each one is a prompt run later and
// keeps the server up until it fires; past this many a model is looping, not
// planning, and the bound stops it before it fills the store.
inline constexpr std::size_t kMaxSchedulesPerSession = 20;

// Schedules the server holds at once, every session's together: the store
// and every pass over it stay small, whatever many sessions ask.
inline constexpr std::size_t kMaxSchedules = 200;

// The longest prompt a schedule keeps. It is an instruction for a later turn,
// not a document: anything longer belongs in a file the prompt names.
inline constexpr std::size_t kMaxPromptBytes = 16 * 1024;

// How far ahead a one-time schedule may be set: a year. Past that a server
// waiting for it is the wrong tool.
inline constexpr std::chrono::minutes kMaxHorizon{366LL * 24 * 60};

// How far ahead the next run of a cron expression is looked for. Eight years
// covers every expression that fires at all (February 29 included); one with
// no run inside it never fires and is refused.
inline constexpr int kCronSearchDays = 8 * 366;

// The widest daylight-saving jump a zone makes (two hours: Antarctica/Troll).
// A cron time in a skipped hour is moved past the jump, possibly beyond a
// real run later that night; the next run is the earliest candidate within
// this far of the first one found.
inline constexpr int kMaxDstShiftMinutes = 120;

// The timer's longest sleep. The wait runs on the monotonic clock, which
// stops while the machine sleeps; waking at least this often notices a wall
// clock that moved on (a laptop opened again) and fires what came due.
inline constexpr std::chrono::seconds kWakeSlice{30};

// A fire the server could not take yet -- it is still starting, the
// session's queue refused the prompt, or reopening the session failed -- is
// tried again after this long ...
inline constexpr std::chrono::seconds kRetryDelay{2};
// ... this many times (about two minutes), then given up with a log line: a
// server that cannot deliver by then will not, and a schedule that retries
// forever would keep it up forever.
inline constexpr int kMaxFireAttempts = 60;

// A prompt delivered this long after it was due says it is late, and when it
// was due: the server was down, or the machine asleep, when it came due.
inline constexpr std::chrono::minutes kLateAfter{2};

// The missed runs of a recurring schedule a late note counts, at most: past
// it the note says "more than". Counting walks the cron, run by run.
inline constexpr int kMaxMissedCounted = 1000;

// A listing shows this many characters of each prompt's first line.
inline constexpr std::size_t kListedPromptChars = 80;

}  // namespace minimal::scheduler
