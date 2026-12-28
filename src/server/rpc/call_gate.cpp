#include "minimal/rpc/call_gate.hpp"

#include <string>
#include <utility>

#include "minimal/common/server_handover.hpp"

namespace minimal::rpc {

grpc::Status DrainingStatus() {
    return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                        "the server is shutting down; reconnect to reach a fresh one",
                        std::string(common::kServerDrainingDetail));
}

CallGate::Admission::Admission(Admission&& other) noexcept
    : gate_(std::exchange(other.gate_, nullptr)), status_(std::move(other.status_)) {}

CallGate::Admission::~Admission() {
    if (gate_ != nullptr) gate_->Leave();
}

CallGate::Admission CallGate::Admit() {
    const std::lock_guard lock(mutex_);
    if (state_ == State::kClosed) {
        ++refused_;
        return Admission(nullptr, DrainingStatus());
    }
    // A call reaching a draining server cancels the drain: it arrived before
    // the listener closed, so it is served.
    state_ = State::kServing;
    ++in_flight_;
    ++admitted_;
    return Admission(this, grpc::Status::OK);
}

void CallGate::Leave() {
    const std::lock_guard lock(mutex_);
    --in_flight_;
}

bool CallGate::BeginDrain(std::uint64_t admitted_seen) {
    const std::lock_guard lock(mutex_);
    if (state_ != State::kServing || in_flight_ != 0 || admitted_ != admitted_seen) return false;
    state_ = State::kDraining;
    return true;
}

bool CallGate::CommitDrain(const std::function<bool()>& still_idle) {
    bool committed = false;
    {
        const std::lock_guard lock(mutex_);
        if (state_ != State::kDraining) return false;  // a call cancelled it, or closed
        try {
            committed = in_flight_ == 0 && (!still_idle || still_idle());
        } catch (...) {
            // Not stuck draining: the next idle exit would never begin.
            state_ = State::kServing;
            throw;
        }
        state_ = committed ? State::kClosed : State::kServing;
    }
    if (committed) closed_cv_.notify_all();
    return committed;
}

void CallGate::AbortDrain() {
    const std::lock_guard lock(mutex_);
    if (state_ == State::kDraining) state_ = State::kServing;
}

void CallGate::Close() {
    {
        const std::lock_guard lock(mutex_);
        state_ = State::kClosed;
    }
    closed_cv_.notify_all();
}

bool CallGate::WaitClosed(std::chrono::milliseconds wait) {
    std::unique_lock lock(mutex_);
    return closed_cv_.wait_for(lock, wait, [this] { return state_ == State::kClosed; });
}

CallGate::State CallGate::state() const {
    const std::lock_guard lock(mutex_);
    return state_;
}

std::size_t CallGate::in_flight() const {
    const std::lock_guard lock(mutex_);
    return in_flight_;
}

std::uint64_t CallGate::admitted() const {
    const std::lock_guard lock(mutex_);
    return admitted_;
}

std::uint64_t CallGate::refused() const {
    const std::lock_guard lock(mutex_);
    return refused_;
}

}  // namespace minimal::rpc
