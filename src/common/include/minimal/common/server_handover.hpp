#pragma once

// What the client and the server share about handing a socket over from a
// server that is exiting to the next one (ARCHITECTURE.md, "Server
// lifetime").
//
// THE SPAWN LOCK, `<socket>.spawn.lock`. A client holds it while it judges
// the socket and, finding no server, starts one: concurrent clients start one
// server, not several. An exiting server takes it before its gate closes (the
// idle one as its drain commits; a signal's waiting, boundedly, for a client
// that holds it) and holds it until the process is gone --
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
#include <mutex>
#include <string_view>

namespace minimal::common {

// The status details (grpc::Status::error_details) of the UNAVAILABLE a
// draining server answers with: "this server is exiting; reach the next one".
inline constexpr std::string_view kServerDrainingDetail = "minimal.server.draining";

std::filesystem::path SpawnLockPath(const std::filesystem::path& socket_path);

// THE LIVENESS PIPE (--spawn-status-fd). A client that spawns a server keeps
// the read end; the server holds the write end and never writes. Its exit is
// the client's EOF; the other way, the client keeps its end until the server
// is held by its call, so a closed read end with no call in yet says the
// client quit before it called (rpc::ServerHousekeeping::Config::spawner_gone).
// Whether the read end of the pipe `write_fd` writes to is closed. Never
// blocks; false for a descriptor that is not open.
bool PipeReaderClosed(int write_fd);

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
    // Releases a held lock -- unless HoldUntilExit latched it. It can be
    // taken again.
    void Release();
    // An exiting server's: takes the lock without waiting, and keeps it --
    // every later Release() is a no-op -- until this object (in effect the
    // process) is gone. Latched even when the lock is busy, so a drain giving
    // up concurrently cannot release what a shutdown by signal relies on.
    // False when a client held it at that moment: the idle exit never gets
    // here without the lock (its drain takes it first, or does not exit).
    bool HoldUntilExit();
    // The same, waiting for a client that holds the lock until `deadline`
    // (retrying every `poll`): a shutdown by signal's, which has not taken
    // it yet. Latched from the start. False when the deadline passed first --
    // that client is then mid-probe or mid-spawn, and a server it starts may
    // race this one's teardown.
    bool HoldUntilExit(std::chrono::steady_clock::time_point deadline,
                       std::chrono::milliseconds poll);

private:
    bool TryAcquireLocked();

    std::mutex mutex_;  // orders HoldUntilExit against Release
    bool held_until_exit_ = false;
    int fd_;
};

}  // namespace minimal::common
