#pragma once

// What the client and the server share about handing a socket over from a
// server that is exiting to the next one (ARCHITECTURE.md, "Server
// lifetime").
//
// THE SPAWN LOCK, `<socket>.spawn.lock`. A client holds it while it judges
// the socket and, finding no server, starts one: concurrent clients start one
// server, not several. An exiting server takes it as it commits to the exit
// (a signal's or the idle one) and holds it until the process is gone --
// past its listener and socket file, through the teardown that still holds
// the stores' locks -- so a client that waits for the lock finds either no
// server (and starts one) or the next one, never the one on its way out.
//
// flock, not fcntl: an flock belongs to the open file description, so two
// clients in one process exclude each other too, and it dies with its holder
// -- a process killed while holding it never wedges the next. The file is
// never unlinked: removing a lock file races the next opener onto a
// different inode.

#include <chrono>
#include <filesystem>
#include <string_view>

namespace minimal::common {

// The status details (grpc::Status::error_details) of the UNAVAILABLE a
// draining server answers with: "this server is exiting; reach the next one".
inline constexpr std::string_view kServerDrainingDetail = "minimal.server.draining";

std::filesystem::path SpawnLockPath(const std::filesystem::path& socket_path);

class SpawnLock {
public:
    // Opens (creating) the lock file beside `socket_path`; takes nothing yet.
    explicit SpawnLock(const std::filesystem::path& socket_path);
    ~SpawnLock();  // releases
    SpawnLock(const SpawnLock&) = delete;
    SpawnLock& operator=(const SpawnLock&) = delete;

    // A lock that cannot be taken at all (the file would not open, the
    // filesystem refuses flock) counts as held: it narrows a race, it must
    // never be the reason a server does not start -- or does not exit.
    bool TryAcquire();
    // Retries every `poll` until `deadline`; false when it passed first.
    bool AcquireBy(std::chrono::steady_clock::time_point deadline,
                   std::chrono::milliseconds poll);
    // Releases a held lock; a no-op otherwise. It can be taken again.
    void Release();

private:
    int fd_;
};

}  // namespace minimal::common
