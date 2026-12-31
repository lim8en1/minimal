#pragma once

// sidecar policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>
#include <cstdint>

#include "minimal/common/units.hpp"

namespace minimal::sidecar {

// Drain-poll slice: the bound on how late a cancel or a deadline is noticed
// while a child is quiet. Well under human reaction time; long enough that
// an idle child costs no measurable CPU.
inline constexpr std::chrono::milliseconds kDrainSlice{50};

// WNOHANG poll interval while waiting for a child to exit (after EOF, after a
// kill, during a terminate grace). A child usually exits within a few of
// these; shorter only burns wake-ups.
inline constexpr std::chrono::milliseconds kReapPollInterval{10};

// How long a process group asked to stop (SIGTERM) gets to wind down before
// SIGKILL: a program that handles TERM -- a headless `minimal run` cancels its
// turn on the server, a build tool cleans up -- needs a moment, and SIGKILL
// straight away leaves that work running or half-written. Seconds, because
// it is paid only by a process that ignores the request.
inline constexpr std::chrono::milliseconds kTerminateGrace{5000};

// How often a stop whose leader has already exited re-lists the leader's
// group for a live member (the reap waits until there is none). The listing
// walks /proc on Linux; a member usually dies with its leader or holds out
// for the whole grace, so a slower check only delays the reap by this much.
inline constexpr std::chrono::milliseconds kGroupMemberProbeInterval{50};

// Ceiling on the reap after SIGKILL. SIGKILL ends any process not stuck in
// uninterruptible disk sleep (D state) almost at once; this only bounds that
// case, so the caller reports an undetermined status instead of hanging.
// Generous because giving up leaves a zombie.
inline constexpr std::chrono::milliseconds kPostKillReapCeiling{5000};

// Ceiling on reading what a finished run left buffered in its pipes. The
// writers are gone, so that is at most a pipe buffer per pipe -- microseconds
// of reads; this bounds only a descendant that left the process group and
// keeps writing, which would otherwise hold the caller forever.
inline constexpr std::chrono::milliseconds kFinalDrainCeiling{1000};

// How long a task registry waits for its watchers before it goes
// (TaskRegistry::WaitForWatchers: a plugin's shutdown, the destructor). By
// then every session is gone, so each process watcher is stopping, and the
// ceilings above bound that: a cancel noticed within a drain slice, the
// terminate grace, the reap after SIGKILL, the final drain -- plus a second
// for the result and the end it reports. A watcher past it is stuck: a child
// in uninterruptible sleep, killed once more by a failed body's cleanup, or a
// seam that blocks. The exit goes on without it.
inline constexpr std::chrono::milliseconds kWatcherWindDownCeiling =
    kDrainSlice + kTerminateGrace + kPostKillReapCeiling + kFinalDrainCeiling +
    std::chrono::seconds(1);

// One read() from a child's pipe. A pipe buffers tens of KiB; a fraction of
// that per read keeps the drain loop turning over the other pipes and
// cancellation between reads.
inline constexpr std::size_t kPipeReadChunkBytes = 8 * common::kKiB;

// How far RLIMIT_CPU sits past a wall-clock deadline it backs up. The limit
// only exists for what the deadline's group kill cannot reach (a descendant
// that left the group keeps the inherited limit); it must never fire first on
// a healthy child, or the run dies of SIGXCPU instead of reporting "timed
// out". CPU time is summed over threads and a loaded machine stretches wall
// time unevenly, so the margin is generous: python runs under load were the
// case that needed it.
inline constexpr std::chrono::seconds kCpuBackstopGrace{30};

// RLIMIT_FSIZE backstop: the largest file a launched child may write. Far
// past any file a command or script legitimately produces in a session, low
// enough that a runaway `yes > out` stops long before it fills the disk.
// Every launcher shares it; the bash and python plugins expose it as a
// config default.
inline constexpr std::int64_t kFileSizeBackstopBytes = common::kGiB;

// Finished background-task records kept per session for List(); running ones
// are never dropped. Enough to look back over a working session; the oldest
// go first.
inline constexpr std::size_t kMaxFinishedTaskRecordsPerSession = 32;

// The one-time `systemd-run --user --scope true` probe (memory_scope.hpp): a
// reachable user manager answers in tens of milliseconds; a wedged bus must
// not stall the first spawn for long.
inline constexpr std::chrono::milliseconds kMemoryScopeProbeTimeout{5000};
// The ceiling the probe asks for: any valid MemoryMax proves the property is
// accepted; 100% cannot constrain /bin/true.
inline constexpr int kMemoryScopeProbePercent = 100;
// Room for systemd-run's one-line refusal, logged when the probe fails.
inline constexpr std::int64_t kMemoryScopeProbeOutputBytes = 4 * static_cast<std::int64_t>(common::kKiB);

}  // namespace minimal::sidecar
