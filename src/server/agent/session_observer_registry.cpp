#include "minimal/agent/session_observer_registry.hpp"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

namespace minimal::agent {

SessionObserverRegistry::SessionObserverRegistry(common::Logger& logger,
                                                 std::size_t task_queue_size)
    : logger_(logger), executor_("session observer", task_queue_size, logger) {}

SessionObserverRegistry::~SessionObserverRegistry() { Shutdown(); }

void SessionObserverRegistry::Shutdown() {
    // Closing drains the backlog first, so observer calls already queued still
    // run -- OnSessionEnded at shutdown is exactly the notification a plugin
    // needs in order to release per-session state.
    executor_.Stop(common::SerialExecutor::Backlog::kRun);
    // Then release the observers, so their destructors (a plugin joining its
    // own worker) run NOW, while whatever the caller keeps alive past this
    // point is still standing. Swapped out under the lock and destroyed
    // outside it: an observer destructor must not run holding mutex_.
    std::vector<std::shared_ptr<SessionObserver>> released;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        released.swap(observers_);
        owners_.clear();
    }
}

void SessionObserverRegistry::Register(std::shared_ptr<SessionObserver> observer) {
    if (observer == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    observers_.push_back(std::move(observer));
    owners_.push_back(attribution_);
}

void SessionObserverRegistry::SetAttribution(std::string plugin_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_ = std::move(plugin_name);
}

void SessionObserverRegistry::ClearAttribution() {
    std::lock_guard<std::mutex> lock(mutex_);
    attribution_.clear();
}

std::size_t SessionObserverRegistry::CountOwnedBy(const std::string& plugin_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::size_t>(std::count(owners_.begin(), owners_.end(), plugin_name));
}

void SessionObserverRegistry::RemoveByAttribution(std::string plugin_name) {
    // Destroyed after the unlock, as in Shutdown: an observer destructor must
    // not run holding mutex_.
    std::vector<std::shared_ptr<SessionObserver>> released;
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::size_t i = observers_.size(); i-- > 0;) {
        if (owners_[i] != plugin_name) continue;
        released.push_back(std::move(observers_[i]));
        observers_.erase(observers_.begin() + static_cast<std::ptrdiff_t>(i));
        owners_.erase(owners_.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

std::size_t SessionObserverRegistry::observer_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return observers_.size();
}

void SessionObserverRegistry::Dispatch(std::string_view kind, std::string_view session_id,
                                       std::function<void(SessionObserver&)> call) {
    // Held across the post: a post refused after Shutdown's Stop then drops
    // its snapshot while observers_ still holds every reference, so no
    // observer is destroyed here after Shutdown released them. TryPost never
    // blocks, and nothing waits on the executor under this lock. The drop's
    // warning is logged after it: the sink may block on I/O.
    std::size_t dropped = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (observers_.empty()) return;
        std::vector<std::shared_ptr<SessionObserver>> snapshot = observers_;

        // TryPost, NEVER a blocking post, and the containment property this class advertises is
        // the reason. Push blocks at the queue's cap, and the threads that dispatch
        // are not allowed to block: NotifySessionCreated runs inside Session's
        // constructor, which SessionRegistry::CreateResolved calls from the gRPC
        // HANDLER thread, and NotifySessionEnded runs from Session::Terminate on the
        // reaper and in ~SessionRegistry. So a wedged observer -- the documented
        // failure mode, "sessions keep running; only notifications stop" -- would
        // fill the queue and then block session creation and teardown outright,
        // including the one thread the three-thread topology forbids from blocking.
        //
        // Dropping a notification to a consumer that has stopped consuming is the
        // correct degradation; stalling the transport is not. Counted rather than
        // silent, because a plugin that misses an OnSessionEnded leaks its
        // per-session state and the only evidence would otherwise be the leak.
        if (!executor_.TryPost([this, snapshot = std::move(snapshot), call = std::move(call)] {
            for (const auto& observer : snapshot) {
                // Observers are plugin code, so a throw is expected rather than
                // exceptional. One misbehaving observer must not stop the others --
                // and must not propagate into the pool thread, which would take down
                // every future notification with it.
                try {
                    call(*observer);
                } catch (const std::exception& e) {
                    logger_.warn("session observer threw: {}", e.what());
                } catch (...) {
                    logger_.warn("session observer threw a non-std exception");
                }
            }
        })) {
            // Refused: the queue is full (a wedged observer) or already stopped
            // (shutdown, which is no drop to report).
            if (executor_.stopped()) return;
            dropped = dropped_.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
    }
    if (dropped > 0) {
        logger_.warn("session observer notification {} for session {} dropped (queue full); {} "
                     "dropped so far",
                     kind, session_id, dropped);
    }
}

void SessionObserverRegistry::NotifySessionCreated(SessionInfo info) {
    const std::string session_id = info.session_id;
    Dispatch("OnSessionCreated", session_id,
             [info = std::move(info)](SessionObserver& observer) {
                 observer.OnSessionCreated(info);
             });
}

void SessionObserverRegistry::NotifyProviderRound(SessionInfo info, RoundUsage round) {
    const std::string session_id = info.session_id;
    Dispatch("OnProviderRound", session_id,
             [info = std::move(info), round = std::move(round)](SessionObserver& observer) {
                 observer.OnProviderRound(info, round);
             });
}

void SessionObserverRegistry::NotifyBilledCall(SessionInfo info, BilledCall call) {
    const std::string session_id = info.session_id;
    Dispatch("OnBilledCall", session_id,
             [info = std::move(info), call = std::move(call)](SessionObserver& observer) {
                 observer.OnBilledCall(info, call);
             });
}

void SessionObserverRegistry::NotifyBackgroundTask(SessionInfo info,
                                                   tools::BackgroundTaskEvent event) {
    const std::string session_id = info.session_id;
    Dispatch("OnBackgroundTask", session_id,
             [info = std::move(info), event = std::move(event)](SessionObserver& observer) {
                 observer.OnBackgroundTask(info, event);
             });
}

void SessionObserverRegistry::NotifyTurnCompleted(SessionInfo info, TurnSummary summary) {
    const std::string session_id = info.session_id;
    Dispatch("OnTurnCompleted", session_id,
             [info = std::move(info), summary = std::move(summary)](SessionObserver& observer) {
                 observer.OnTurnCompleted(info, summary);
             });
}

void SessionObserverRegistry::NotifyToolExecuted(SessionInfo info, ToolInvocation invocation) {
    const std::string session_id = info.session_id;
    Dispatch("OnToolExecuted", session_id,
             [info = std::move(info),
              invocation = std::move(invocation)](SessionObserver& observer) {
                 observer.OnToolExecuted(info, invocation);
             });
}

void SessionObserverRegistry::NotifySessionRewound(SessionInfo info,
                                                   std::int64_t truncated_to_seq) {
    const std::string session_id = info.session_id;
    Dispatch("OnSessionRewound", session_id,
             [info = std::move(info), truncated_to_seq](SessionObserver& observer) {
                 observer.OnSessionRewound(info, truncated_to_seq);
             });
}

void SessionObserverRegistry::NotifySessionEnded(SessionInfo info) {
    const std::string session_id = info.session_id;
    Dispatch("OnSessionEnded", session_id,
             [info = std::move(info)](SessionObserver& observer) {
                 observer.OnSessionEnded(info);
             });
}

void SessionObserverRegistry::NotifySessionsDeleted(std::vector<std::string> session_ids) {
    // ONE task for the whole batch: a bulk purge is one event, and a task per
    // id let a purge larger than the queue drop the excess on its own. Each
    // id's call is still contained alone, so a throw on one does not cost an
    // observer the rest; a full queue drops (and counts) the batch once.
    if (session_ids.empty()) return;
    std::string label = session_ids.front();
    if (session_ids.size() > 1) {
        label += " and " + std::to_string(session_ids.size() - 1) + " more";
    }
    Dispatch("OnSessionDeleted", label,
             [this, ids = std::move(session_ids)](SessionObserver& observer) {
                 for (const auto& id : ids) {
                     try {
                         observer.OnSessionDeleted(id);
                     } catch (const std::exception& e) {
                         logger_.warn("session observer threw: {}", e.what());
                     } catch (...) {
                         logger_.warn("session observer threw a non-std exception");
                     }
                 }
             });
}

void SessionObserverRegistry::WaitForIdleForTesting() { executor_.WaitForIdle(); }

}  // namespace minimal::agent
