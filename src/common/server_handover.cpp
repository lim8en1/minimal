#include "minimal/common/server_handover.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <thread>

namespace minimal::common {

std::filesystem::path SpawnLockPath(const std::filesystem::path& socket_path) {
    return socket_path.string() + ".spawn.lock";
}

SpawnLock::SpawnLock(const std::filesystem::path& socket_path)
    : fd_(::open(SpawnLockPath(socket_path).c_str(), O_RDWR | O_CREAT | O_CLOEXEC,
                 S_IRUSR | S_IWUSR)) {}

SpawnLock::~SpawnLock() {
    if (fd_ >= 0) ::close(fd_);  // releases a held lock with it
}

bool SpawnLock::TryAcquire() {
    if (fd_ < 0 || ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return true;
    return errno != EWOULDBLOCK && errno != EINTR;
}

bool SpawnLock::AcquireBy(std::chrono::steady_clock::time_point deadline,
                          std::chrono::milliseconds poll) {
    while (!TryAcquire()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(poll);
    }
    return true;
}

void SpawnLock::Release() {
    if (fd_ >= 0) ::flock(fd_, LOCK_UN);
}

}  // namespace minimal::common
