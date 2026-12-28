#pragma once

// The admission gate at the head of every RPC handler, and the server's drain
// state.
//
// Every handler is admitted here before it touches anything; the admission
// counts the call as in flight until the handler returns (a session stream,
// a plugin subscription and a client's presence hold for their whole life).
// The idle exit (ServerHousekeeping) drains through the same gate, so
// "nothing is in flight" and "start exiting" are decided under one lock --
// no call can be admitted between the check and the decision.
//
// THE DRAIN, in three steps:
//   BeginDrain   serving -> draining, only with nothing in flight. A call
//                arriving now is admitted and CANCELS the drain (back to
//                serving): a client that reached the listener in time is
//                served, not turned away.
//   CommitDrain  draining -> closed, only when no call cancelled it and the
//                caller's `still_idle` agrees. Past this point the server is
//                going: the listener closes next.
//   closed       every call is refused with DrainingStatus(), which a client
//                recognises (client::IsServerDraining) and answers by reaching
//                a fresh server -- never a raw transport failure. Close()
//                jumps here directly (shutdown by signal).

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

#include <grpcpp/grpcpp.h>

namespace minimal::rpc {

// The refusal a closed gate answers with: UNAVAILABLE, marked as a drain in
// the status details (common::kServerDrainingDetail) so a client can tell
// "this server is exiting, reach the next one" from any other outage.
grpc::Status DrainingStatus();

class CallGate {
public:
    enum class State { kServing, kDraining, kClosed };

    // One admitted call (ok()), or a refusal carrying the status to return.
    // Move-only; the admitted call leaves the in-flight count on destruction.
    class Admission {
    public:
        Admission(Admission&& other) noexcept;
        Admission& operator=(Admission&&) = delete;
        Admission(const Admission&) = delete;
        Admission& operator=(const Admission&) = delete;
        ~Admission();

        bool ok() const { return status_.ok(); }
        const grpc::Status& status() const { return status_; }

    private:
        friend class CallGate;
        Admission(CallGate* gate, grpc::Status status) : gate_(gate), status_(std::move(status)) {}
        CallGate* gate_;  // non-null while counted in flight
        grpc::Status status_;
    };

    CallGate() = default;
    CallGate(const CallGate&) = delete;
    CallGate& operator=(const CallGate&) = delete;

    // Admits a call unless the gate is closed; a call admitted while
    // draining cancels the drain.
    Admission Admit();

    // serving -> draining with nothing in flight and no call admitted since
    // `admitted_seen` (the caller's last admitted() read: a call that came
    // and went since then is activity too); false otherwise.
    bool BeginDrain(std::uint64_t admitted_seen);
    // draining -> closed when no call cancelled the drain and `still_idle()`
    // holds; otherwise back to serving. True when the drain committed.
    // `still_idle` runs under the gate's lock, so that no call is admitted
    // between its answer and the commit: it must not call back into this
    // gate. A throw from it leaves the gate serving and propagates.
    bool CommitDrain(const std::function<bool()>& still_idle);
    // draining -> serving (the drain gave up on its own).
    void AbortDrain();
    // Closes the gate whatever its state (shutdown by signal). Idempotent.
    void Close();

    // Waits up to `wait` for the gate to close; true once it has.
    bool WaitClosed(std::chrono::milliseconds wait);

    State state() const;
    std::size_t in_flight() const;
    // Calls admitted so far: non-zero once the first client arrived, and a
    // change between two reads means a call came (and maybe went) between.
    std::uint64_t admitted() const;
    // Calls refused because the gate was closed.
    std::uint64_t refused() const;

private:
    void Leave();

    mutable std::mutex mutex_;
    std::condition_variable closed_cv_;
    State state_ = State::kServing;
    std::size_t in_flight_ = 0;
    std::uint64_t admitted_ = 0;
    std::uint64_t refused_ = 0;
};

}  // namespace minimal::rpc
