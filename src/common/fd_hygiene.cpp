#include "minimal/common/fd_hygiene.hpp"

#include "minimal/common/policy.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>

#include <climits>
#include <cstdlib>

#if defined(__APPLE__)
#include <notify.h>
#include <sys/sysctl.h>
#endif

namespace minimal::common {

std::optional<OpenFileLimit> RaiseOpenFileLimit() {
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) return std::nullopt;
    rlim_t target = std::min(limit.rlim_max, static_cast<rlim_t>(kOpenFileLimitTarget));
#if defined(__APPLE__)
    // setrlimit refuses a soft limit above the per-process ceiling (and
    // RLIM_INFINITY outright), whatever the hard limit says.
    int per_process = 0;
    std::size_t size = sizeof(per_process);
    if (::sysctlbyname("kern.maxfilesperproc", &per_process, &size, nullptr, 0) == 0 &&
        per_process > 0) {
        target = std::min(target, static_cast<rlim_t>(per_process));
    }
#endif
    if (limit.rlim_cur >= target) return std::nullopt;
    const OpenFileLimit raised{limit.rlim_cur, target};
    limit.rlim_cur = target;
    if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) return std::nullopt;
    return raised;
}

std::size_t MarkInheritedFdsCloseOnExec() {
    std::size_t marked = 0;

    // /proc/self/fd (Linux) and /dev/fd (macOS) both enumerate the calling
    // process's own descriptors. The listing directory's descriptor is
    // skipped; opendir marks it close-on-exec on the platforms this tree
    // targets, and even if one ever leaked it is self-healing on the next run.
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) dir = ::opendir("/dev/fd");
    if (dir == nullptr) return 0;
    const int dir_fd = ::dirfd(dir);

    while (const dirent* entry = ::readdir(dir)) {
        char* end = nullptr;
        const long fd = std::strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end != '\0') continue;  // not a number
        // Past INT_MAX the int cast would land on another descriptor.
        if (fd <= 2 || fd > INT_MAX || fd == dir_fd) continue;
        const int flags = ::fcntl(static_cast<int>(fd), F_GETFD);
        if (flags < 0) continue;  // closed between the listing and now
        if ((flags & FD_CLOEXEC) != 0) continue;
        // Only counted on success: a failed F_SETFD leaves the descriptor
        // exactly as inheritable as before, and the count feeds a startup log
        // line callers read as "this many descriptors are now secured".
        if (::fcntl(static_cast<int>(fd), F_SETFD, flags | FD_CLOEXEC) != 0) continue;
        ++marked;
    }
    ::closedir(dir);
    return marked;
}

void PrepareForFork() {
#if defined(__APPLE__)
    // Any libnotify call runs the run-once initialization (or waits for a
    // concurrent one to finish); a token check needs no IPC.
    static const bool initialized = [] {
        (void)::notify_is_valid_token(0);
        return true;
    }();
    (void)initialized;
#endif
}

}  // namespace minimal::common
