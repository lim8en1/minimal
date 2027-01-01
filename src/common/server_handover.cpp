#include "minimal/common/server_handover.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <thread>

namespace minimal::common {

std::filesystem::path SpawnLockPath(const std::filesystem::path& socket_path) {
    return socket_path.string() + ".spawn.lock";
}

namespace {

// Retried on EINTR: a failed open counts as "lock held" for the object's
// whole life, so an interrupted one must not turn the lock off.
int OpenLockFile(const std::filesystem::path& path) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

}  // namespace

bool PipeReaderClosed(int write_fd) {
    // POLLOUT asked for: macOS reports the closed reader (POLLHUP) only then,
    // Linux as POLLERR either way. An open pipe with room answers POLLOUT
    // alone.
    pollfd entry{write_fd, POLLOUT, 0};
    if (::poll(&entry, 1, 0) <= 0) return false;
    return (entry.revents & (POLLHUP | POLLERR)) != 0;
}

SpawnLock::SpawnLock(const std::filesystem::path& socket_path)
    : fd_(OpenLockFile(SpawnLockPath(socket_path))) {}

SpawnLock::~SpawnLock() {
    if (fd_ >= 0) ::close(fd_);  // releases a held lock with it
}

bool SpawnLock::TryAcquireLocked() {
    if (fd_ < 0) return true;
    int rc = 0;
    do {
        rc = ::flock(fd_, LOCK_EX | LOCK_NB);
    } while (rc != 0 && errno == EINTR);
    return rc == 0 || errno != EWOULDBLOCK;
}

bool SpawnLock::TryAcquire() {
    const std::lock_guard lock(mutex_);
    return TryAcquireLocked();
}

bool SpawnLock::HoldUntilExit() {
    const std::lock_guard lock(mutex_);
    held_until_exit_ = true;
    return TryAcquireLocked();
}

bool SpawnLock::HoldUntilExit(std::chrono::steady_clock::time_point deadline,
                              std::chrono::milliseconds poll) {
    {
        const std::lock_guard lock(mutex_);
        held_until_exit_ = true;
    }
    return AcquireBy(deadline, poll);
}

bool SpawnLock::AcquireBy(std::chrono::steady_clock::time_point deadline,
                          std::chrono::milliseconds poll) {
    while (!TryAcquire()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        std::this_thread::sleep_for(
            std::min<std::chrono::steady_clock::duration>(poll, deadline - now));
    }
    return true;
}

void SpawnLock::Release() {
    const std::lock_guard lock(mutex_);
    if (fd_ >= 0 && !held_until_exit_) ::flock(fd_, LOCK_UN);
}

}  // namespace minimal::common
