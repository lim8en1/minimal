#pragma once

// A bound on the server's startup, from argument parsing to listening.
//
// A server that hangs before it listens is unreachable AND keeps plugins.db's
// lock: the idle reaper only runs once serving, and the client that spawned it
// never learns its pid (server_spawn.cpp's double fork), so every later start
// fails on that lock until someone finds the process and kills it. Past the
// deadline the process ends instead: by default with a FATAL line on stderr
// -- the spawn log, which the client reads back -- and _exit, because the
// stuck thread may hold any lock an orderly exit would need.

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace minimal::startup {

class StartupDeadline {
public:
    using Expired = std::function<void()>;

    // Arms at once. `on_expired` runs on the deadline's own thread when
    // Disarm() has not been called within `budget`; empty means the default
    // above.
    explicit StartupDeadline(std::chrono::milliseconds budget, Expired on_expired = {});
    // Disarms: every return before listening leaves through here.
    ~StartupDeadline();
    StartupDeadline(const StartupDeadline&) = delete;
    StartupDeadline& operator=(const StartupDeadline&) = delete;

    // Startup finished (listening, or an orderly exit before it).
    void Disarm();

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool disarmed_ = false;
    std::thread thread_;
};

}  // namespace minimal::startup
