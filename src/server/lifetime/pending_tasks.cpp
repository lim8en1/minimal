#include "minimal/lifetime/pending_tasks.hpp"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

namespace minimal::lifetime {

struct PendingTasks::Shared {
    mutable std::mutex mutex;
    mutable std::condition_variable cancelled_cv;
    std::map<std::uint64_t, Entry> entries;  // ordered by id: oldest first
    std::uint64_t next_id = 1;  // 0 is a handle not yet registered
    // The latest Begin's started_at; the clock's minimum before the first,
    // so the first start is the clock's own reading wherever it stands (a
    // default time_point is the epoch, which a clock set before 1970 would
    // be held at).
    std::chrono::system_clock::time_point last_started =
        std::chrono::system_clock::time_point::min();
    bool cancelled = false;
};

class PendingTasks::Handle final : public PendingTask {
public:
    Handle(std::shared_ptr<Shared> shared, std::uint64_t id)
        : shared_(std::move(shared)), id_(id) {}
    ~Handle() override {
        const std::lock_guard lock(shared_->mutex);
        shared_->entries.erase(id_);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    // Under shared_->mutex, as the entry for `id` goes in.
    void Register(std::uint64_t id) { id_ = id; }

    bool cancel_requested() const override {
        const std::lock_guard lock(shared_->mutex);
        return shared_->cancelled;
    }

    bool WaitForCancel(std::chrono::milliseconds wait) const override {
        std::unique_lock lock(shared_->mutex);
        return shared_->cancelled_cv.wait_for(lock, wait, [this] { return shared_->cancelled; });
    }

private:
    std::shared_ptr<Shared> shared_;
    std::uint64_t id_;
};

PendingTasks::PendingTasks() : shared_(std::make_shared<Shared>()) {}

PendingTasks::~PendingTasks() = default;

std::unique_ptr<PendingTask> PendingTasks::Begin(std::string name) {
    // The handle first, outside the lock (its destructor takes it, and runs
    // after the guard below on a throw): an allocation that throws leaves
    // nothing registered, and once the entry is in, the handle that ends it
    // already exists.
    auto handle = std::make_unique<Handle>(shared_, 0);
    const std::lock_guard lock(shared_->mutex);
    // The id and the start time are taken with the insert, under one lock:
    // a listing sees entries in id order with their start times in the same
    // order, never a later id that went in first. The wall clock is not
    // monotonic: a start read after a step back is held at the one before.
    const std::uint64_t id = shared_->next_id++;
    shared_->last_started = std::max(shared_->last_started, std::chrono::system_clock::now());
    shared_->entries.emplace(
        id, Entry{id, std::move(name), shared_->cancelled ? State::kCancelling : State::kRunning,
                  shared_->last_started});
    handle->Register(id);
    return handle;
}

std::vector<PendingTasks::Entry> PendingTasks::Snapshot() const {
    const std::lock_guard lock(shared_->mutex);
    std::vector<Entry> out;
    out.reserve(shared_->entries.size());
    for (const auto& [id, entry] : shared_->entries) out.push_back(entry);
    return out;
}

std::size_t PendingTasks::Count() const {
    const std::lock_guard lock(shared_->mutex);
    return shared_->entries.size();
}

void PendingTasks::CancelAll() {
    {
        const std::lock_guard lock(shared_->mutex);
        shared_->cancelled = true;
        for (auto& [id, entry] : shared_->entries) entry.state = State::kCancelling;
    }
    shared_->cancelled_cv.notify_all();
}

}  // namespace minimal::lifetime
