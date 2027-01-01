#pragma once

// tools policy: every value here is a judgment call, not a fact or a
// derivation, and states why it is what it is. See ARCHITECTURE.md
// "Policy constants".

#include <chrono>
#include <cstddef>

#include "minimal/common/units.hpp"

namespace minimal::tools {

// Bytes inspected to decide a file is binary: the head of a text file never
// holds a NUL, and a binary's header almost always does within this.
inline constexpr std::size_t kBinarySniffBytes = 8 * common::kKiB;

// One line's ceiling when no max_line_length is configured: the reader's
// memory tracks its limit, and "no truncation" must not mean "a whole file for
// one line". No real source line reaches it.
inline constexpr std::size_t kHardLineCapBytes = common::kMiB;

// Advisor threads launched and not yet exited. An abandoned one is harmless,
// but an advisor that wedges on every call would add one per Ask; past this
// the advisor is skipped and the human is asked directly.
inline constexpr int kMaxAbandonedAdvisors = 8;
// The same ceiling over every session's checkers together (the host's count,
// PermissionAdvisorRegistry::advisor_threads): each session and subagent has
// its own checker, so the per-checker one alone let a wedged shared advisor
// hold kMaxAbandonedAdvisors threads per session. Above any normal number of
// advisor calls in flight at once.
inline constexpr std::size_t kMaxAdvisorThreads = 32;

// How long the exit waits for advise threads still running (an abandoned
// one: PermissionAdvisorRegistry::WaitForAdvisorThreads) before the plugins
// stop. Every session has ended by then, so each thread's cancel probe reads
// cancelled: an advisor keeping the cancellation contract notices it within
// the host's poll slice, or within an HTTP transfer's abort check (libcurl's
// progress callback, about once a second while a transfer is idle). One
// past it ignores the contract; the exit goes on without it.
inline constexpr std::chrono::milliseconds kAdvisorWindDownCeiling = std::chrono::seconds(2);

// Spilled tool outputs kept per session (tool_output_spill.hpp). A model
// rarely reaches back past the last few cut outputs; the bound keeps a long
// session from filling the project's .minimal/ with logs nobody reads.
inline constexpr std::size_t kSpillKeepPerSession = 50;

// One spill file's ceiling: a chatty background command streams into its
// spill for as long as it runs, and the file is for read and grep, not an
// archive. Far past any build log a model pages through; with
// kSpillKeepPerSession it bounds a session's spills on disk.
inline constexpr std::size_t kSpillMaxBytes = 64 * common::kMiB;
// The written bytes a spill remembers to find a character the ceiling's cut
// would tear: the longest UTF-8 sequence.
inline constexpr std::size_t kSpillTailBytes = 4;

// A background task's label (BackgroundTaskEvent::command) from the first line
// of what started it -- a python snippet, a subagent's task: a tasks-panel row
// and a wait_tasks line, not the text itself.
inline constexpr std::size_t kTaskLabelChars = 80;

// Dangling symlinks followed when confining a path that need not exist yet
// (path_confinement.cpp): Linux's own MAXSYMLINKS. A chain past it is a loop,
// or as good as one, and fails closed as the kernel's ELOOP would.
inline constexpr int kMaxDanglingSymlinkHops = 40;

}  // namespace minimal::tools
