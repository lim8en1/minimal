#include "minimal/rpc/server_housekeeping.hpp"

#include <exception>
#include <stdexcept>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::rpc {

ServerHousekeeping::ServerHousekeeping(Config config) : config_(std::move(config)) {
    if (static_cast<bool>(config_.take_spawn_lock) !=
        static_cast<bool>(config_.release_spawn_lock)) {
        throw std::invalid_argument(
            "ServerHousekeeping: take_spawn_lock and release_spawn_lock go together");
    }
    // Only where an idle exit can happen: a daemon (or a server without a
    // gate) has no first client to wait for.
    if (config_.tasks != nullptr && ExitEnabled()) {
        awaiting_first_client_ = config_.tasks->Begin(std::string(kAwaitingFirstClientTask));
        first_client_deadline_ = std::chrono::steady_clock::now() + config_.first_client_wait;
    }
    task_ = std::make_unique<common::PeriodicTask>(
        [interval = config_.tick] { return interval; },
        [this] { Tick(std::chrono::steady_clock::now()); });
}

ServerHousekeeping::~ServerHousekeeping() { Stop(); }

void ServerHousekeeping::Stop() {
    if (task_ != nullptr) task_->Stop();
}

bool ServerHousekeeping::ExitEnabled() const {
    return config_.gate != nullptr && config_.on_exit && config_.idle_grace.count() > 0;
}

bool ServerHousekeeping::Holds() const {
    if (config_.holds && config_.holds()) return true;
    return config_.tasks != nullptr && config_.tasks->HoldingCount() > 0;
}

void ServerHousekeeping::Tick(std::chrono::steady_clock::time_point now) {
    // The exit is committed: the gate is closed and the server going, and
    // its teardown -- not a tick -- closes the stores. A tick only asks for
    // the exit again when on_exit threw: with the gate closed the server
    // refuses every call, and would never go.
    if (exiting()) {
        if (!exit_requested_) RequestExit();
        return;
    }
    auto* gate = config_.gate;
    if (awaiting_first_client_ != nullptr) {
        if (gate->admitted() > 0) {
            awaiting_first_client_.reset();
        } else if (config_.spawner_gone && config_.spawner_gone() && gate->admitted() == 0) {
            // It quit before calling (admitted read again: a spawner lets go
            // only once its hold is in): the wait would only keep a server
            // nobody is coming to.
            common::DefaultLogger().info(
                "the client that started the server left before calling it; it exits once idle");
            awaiting_first_client_.reset();
        } else if (now >= first_client_deadline_) {
            common::DefaultLogger().info(
                "no client arrived within {} ms of the server starting; it exits once idle",
                config_.first_client_wait.count());
            awaiting_first_client_.reset();
        }
    }
    if (ExitEnabled()) {
        // A call admitted since the last tick -- even one already over --
        // restarts the grace here: the gaps between a client's calls, or
        // between one headless run and the next, are not idleness.
        const std::uint64_t admitted = gate->admitted();
        const bool called = admitted != admitted_seen_;
        admitted_seen_ = admitted;
        if (gate->in_flight() > 0 || Holds()) {
            idle_since_.reset();
        } else if (called || !idle_since_) {
            idle_since_ = now;
        } else if (now - *idle_since_ >= config_.idle_grace) {
            TryExit();
            if (exiting()) return;  // this tick committed it: no checkpoint either
        }
    }
    if (config_.periodic_checkpoint) config_.periodic_checkpoint();
}

void ServerHousekeeping::TryExit() {
    auto& gate = *config_.gate;
    // Whatever stops the exit below, the grace starts over: a client that
    // arrived (or holds the spawn lock) is about to make calls.
    idle_since_.reset();
    if (!gate.BeginDrain(admitted_seen_)) return;
    // Until the commit, a throw (a seam, the lock, `holds`) gives the drain
    // up the way a refusal does: the gate back to serving -- or no later
    // drain could begin -- and the lock let go -- or no client could reach
    // or start a server while this one keeps serving. Then it propagates.
    bool lock_taken = false;
    bool committed = false;
    try {
        if (config_.on_drain_begun) config_.on_drain_begun();
        if (config_.take_spawn_lock) {
            lock_taken = config_.take_spawn_lock();
            if (!lock_taken) {
                gate.AbortDrain();
                return;
            }
        }
        committed = gate.CommitDrain([this] { return !Holds(); });
    } catch (...) {
        gate.AbortDrain();  // a no-op past a CommitDrain that reset it
        // A no-op when a shutdown by signal latched the lock meanwhile.
        if (lock_taken) config_.release_spawn_lock();
        throw;
    }
    if (!committed) {
        if (lock_taken) config_.release_spawn_lock();  // ... as above
        return;
    }
    exiting_.store(true, std::memory_order_release);
    common::DefaultLogger().info("idle for {} ms with no client, session or pending task; exiting",
                                 config_.idle_grace.count());
    // The gate is closed: from here on_exit has to run, or the server
    // refuses every call and never goes. A throw from the seam (a test's
    // failed assertion among them) is rethrown only once it has.
    std::exception_ptr seam_failure;
    if (config_.on_drain_committed) {
        try {
            config_.on_drain_committed();
        } catch (...) {
            seam_failure = std::current_exception();
        }
    }
    RequestExit();
    if (seam_failure) std::rethrow_exception(seam_failure);
}

void ServerHousekeeping::RequestExit() {
    try {
        config_.on_exit();
        exit_requested_ = true;
    } catch (const std::exception& error) {
        common::DefaultLogger().error("idle exit: on_exit threw ({}); asking again next tick",
                                      error.what());
    } catch (...) {
        common::DefaultLogger().error("idle exit: on_exit threw; asking again next tick");
    }
}

}  // namespace minimal::rpc
