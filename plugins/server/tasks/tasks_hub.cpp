#include "tasks_hub.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace minimal::tasks {

TasksHub::TasksHub(const TaskIndex& index, std::chrono::milliseconds heartbeat,
                   std::chrono::milliseconds debounce)
    : index_(index), heartbeat_(heartbeat), debounce_(debounce) {}

TasksHub::~TasksHub() { Shutdown(); }

bool TasksHub::AddSink(std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_ || sink == nullptr) return false;
        // Started here, not in the constructor: a server nobody subscribes to
        // never pays for the thread. Before the sink is kept: a failed start
        // refuses this one, not strands it.
        if (!worker_.joinable()) {
            try {
                worker_ = std::thread([this] { Run(); });
            } catch (const std::system_error&) {
                return false;
            }
        }
        sinks_.push_back(std::move(sink));
    }
    cv_.notify_all();  // a worker parked with no sinks wakes
    return true;
}

void TasksHub::MarkDirty(const std::string& session_id) {
    if (session_id.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (stop_ || sinks_.empty()) return;
        dirty_.insert(session_id);
    }
    cv_.notify_all();
}

void TasksHub::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mtx_);
    sinks_.clear();
}

void TasksHub::Run() {
    std::unique_lock<std::mutex> lock(mtx_);
    while (!stop_) {
        // With every subscriber gone there is nobody to heartbeat: park until
        // one subscribes (MarkDirty records nothing meanwhile).
        cv_.wait(lock, [this] { return stop_ || !sinks_.empty(); });
        if (stop_) break;
        cv_.wait_for(lock, heartbeat_, [this] { return stop_ || !dirty_.empty(); });
        if (stop_) break;

        std::vector<std::string> payloads;
        if (dirty_.empty()) {
            payloads.push_back(R"({"type":"heartbeat"})");
        } else {
            // Debounce: one tool round can start several tasks -- let the
            // burst settle so each session is listed once.
            cv_.wait_for(lock, debounce_, [this] { return stop_; });
            if (stop_) break;
            std::set<std::string> dirty = std::move(dirty_);
            dirty_.clear();
            lock.unlock();
            // Replacing, never throwing: a label is producer text verbatim
            // and can be ill-formed UTF-8, and a throw here, on the worker
            // thread's entry, would terminate the server.
            for (const auto& id : dirty) {
                payloads.push_back(nlohmann::json({{"type", "tasks"},
                                                   {"session_id", id},
                                                   {"tasks", TasksJson(index_.List(id))}})
                                       .dump(-1, ' ', false,
                                             nlohmann::json::error_handler_t::replace));
            }
            lock.lock();
            if (stop_) break;
        }

        auto sinks = sinks_;
        lock.unlock();
        std::vector<plugins::PluginSubscriptionSink*> dead;
        for (const auto& sink : sinks) {
            for (const auto& payload : payloads) {
                if (!sink->Push(payload)) {
                    dead.push_back(sink.get());
                    break;
                }
            }
        }
        lock.lock();
        if (!dead.empty()) {
            std::erase_if(sinks_, [&dead](const auto& sink) {
                return std::find(dead.begin(), dead.end(), sink.get()) != dead.end();
            });
        }
    }
}

}  // namespace minimal::tasks
