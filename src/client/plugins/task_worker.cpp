#include "minimal/client/sdk/task_worker.hpp"

#include <exception>
#include <system_error>
#include <utility>

#include "minimal/common/logger.hpp"

namespace minimal::client::plugins {

namespace {

void RunContained(const std::string& name, const std::function<void()>& fn, const char* what) {
    try {
        fn();
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("{}: {}", name, error.what());
    } catch (...) {
        common::DefaultLogger().warn("{}: {} threw a non-standard exception", name, what);
    }
}

}  // namespace

TaskWorker::TaskWorker(std::string name, std::function<void()> after_each)
    : name_(std::move(name)), after_each_(std::move(after_each)) {}

TaskWorker::~TaskWorker() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
        tasks_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void TaskWorker::Post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_) return;
        tasks_.push_back(std::move(task));
        // Started on the first task, not at construction: every view owns a
        // worker, and most views are never opened -- a thread each, parked
        // for the life of the process, bought nothing.
        if (!thread_.joinable()) {
            // Post runs on UI paths (a view's open): a thread that cannot be
            // started (EAGAIN) drops the task, said in the log, rather than
            // throwing into the caller. The next Post tries again.
            try {
                thread_ = std::thread([this] { Run(); });
            } catch (const std::system_error& error) {
                tasks_.clear();
                common::DefaultLogger().warn("{}: could not start its worker: {}", name_,
                                             error.what());
                return;
            }
        }
    }
    cv_.notify_one();
}

void TaskWorker::Run() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mtx_);
            cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
            if (stop_) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        RunContained(name_, task, "a task");
        // Plugin code too (typically a repaint request): an escape here would
        // end the worker thread and with it the process.
        if (after_each_) RunContained(name_, after_each_, "after_each");
    }
}

}  // namespace minimal::client::plugins
