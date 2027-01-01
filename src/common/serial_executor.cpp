#include "minimal/common/serial_executor.hpp"

#include <cassert>
#include <exception>
#include <utility>

namespace minimal::common {

SerialExecutor::SerialExecutor(std::string name, std::size_t capacity, Logger& logger)
    : name_(std::move(name)), logger_(logger), tasks_(capacity) {
    worker_ = std::thread([this] {
        // Set and cleared by the worker itself, so the id is never a finished
        // thread's: after a Stop from a task the worker ends unjoined, and the
        // OS may hand its id to a new thread whose Stop() must still join.
        worker_id_.store(std::this_thread::get_id());
        while (auto task = tasks_.Pop()) {
            try {
                (*task)();
            } catch (const std::exception& error) {
                logger_.warn("{} task threw: {}", name_, error.what());
            } catch (...) {
                logger_.warn("{} task threw a non-standard exception", name_);
            }
            // The closure first: WaitForIdle's caller may then tear down
            // what its captured state's destructors still touch.
            task.reset();
            Finished();
        }
        worker_id_.store(std::thread::id{});
    });
}

SerialExecutor::~SerialExecutor() {
    assert(std::this_thread::get_id() != worker_id_.load() &&
           "SerialExecutor destroyed by one of its own tasks");
    Stop(Backlog::kRun);
}

bool SerialExecutor::TryPost(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++outstanding_;
    }
    try {
        if (tasks_.TryPush(std::move(task))) return true;
    } catch (...) {
        Finished();  // a failed allocation: never queued, as below
        throw;
    }
    Finished();  // never queued, so never finishes on its own
    return false;
}

void SerialExecutor::Stop(Backlog backlog) {
    std::call_once(stop_once_, [&] {
        tasks_.Close();
        if (backlog == Backlog::kDiscard) {
            const std::size_t dropped = tasks_.DiscardPending();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                outstanding_ -= dropped;
            }
            idle_cv_.notify_all();
        }
    });
    if (std::this_thread::get_id() == worker_id_.load()) return;  // the destructor joins
    std::lock_guard<std::mutex> join_lock(join_mutex_);
    if (worker_.joinable()) worker_.join();
}

void SerialExecutor::WaitForIdle() {
    assert(std::this_thread::get_id() != worker_id_.load() && "WaitForIdle called from a task");
    std::unique_lock<std::mutex> lock(mutex_);
    idle_cv_.wait(lock, [this] { return outstanding_ == 0; });
}

void SerialExecutor::Finished() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        --outstanding_;
    }
    idle_cv_.notify_all();
}

}  // namespace minimal::common
