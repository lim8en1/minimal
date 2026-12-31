#include "session_fire_target.hpp"

#include <optional>

#include "minimal/agent/session_support_service.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::scheduler {

FireResult SessionFireTarget::Fire(const std::string& session_id, const std::string& content,
                                   const std::map<std::string, std::string>& meta) {
    if (!channel_registered_ || services_ == nullptr) {
        return {FireOutcome::kLost, "the scheduler channel is not registered"};
    }
    auto* signals =
        static_cast<agent::SignalService*>(services_->Find(agent::kSignalServiceName));
    if (signals == nullptr) return {FireOutcome::kLost, "this host delivers no signals"};

    // Into the session if it is live: nullopt when it is not (or ended
    // between the subscribe and the delivery), for the reopen below.
    std::string not_live;
    const auto deliver = [&]() -> std::optional<FireResult> {
        if (!signals->Subscribe(session_id, kSelector, not_live)) return std::nullopt;
        switch (signals->DeliverExternalTo(session_id, kChannel, kSignal, content, meta)) {
            case agent::SignalDelivery::kDelivered:
                return FireResult{FireOutcome::kDelivered, ""};
            case agent::SignalDelivery::kDropped:
                return FireResult{FireOutcome::kRetry,
                                  "the session refused it: it is ending, or its queue is full"};
            case agent::SignalDelivery::kInvalid:
                return FireResult{FireOutcome::kLost, "the signal was refused"};
            case agent::SignalDelivery::kNoSubscriber:
                not_live = "it ended as the prompt arrived";
                return std::nullopt;
        }
        return std::nullopt;
    };
    if (auto delivered = deliver()) return *delivered;

    auto* support = static_cast<agent::SessionSupportService*>(
        services_->Find(agent::kSessionSupportServiceName));
    if (support == nullptr) return {FireOutcome::kLost, "this host cannot reopen sessions"};
    const agent::SessionReopen reopen = support->ReopenSession(session_id);
    switch (reopen.outcome) {
        case agent::SessionReopenOutcome::kOpen:
            break;
        case agent::SessionReopenOutcome::kGone:
            return {FireOutcome::kGone, reopen.detail};
        case agent::SessionReopenOutcome::kFailed:
            // Maybe for now (a busy store, a shutdown under way), maybe for
            // good (its preset is gone): the bounded retries tell which.
            return {FireOutcome::kRetry, "reopening it failed: " + reopen.detail};
        case agent::SessionReopenOutcome::kUnavailable:
            return {FireOutcome::kRetry, reopen.detail};
    }
    if (auto delivered = deliver()) return *delivered;
    return {FireOutcome::kRetry, "the reopened session is not live: " + not_live};
}

FireResult SessionFireTarget::NotifyCancelled(const std::string& session_id,
                                              const std::string& content,
                                              const std::map<std::string, std::string>& meta) {
    if (!channel_registered_ || services_ == nullptr) {
        return {FireOutcome::kLost, "the scheduler channel is not registered"};
    }
    auto* signals =
        static_cast<agent::SignalService*>(services_->Find(agent::kSignalServiceName));
    if (signals == nullptr) return {FireOutcome::kLost, "this host delivers no signals"};
    // Not live (the reaper closed it, or it was deleted): nothing to tell.
    std::string not_live;
    if (!signals->Subscribe(session_id, kCancelSelector, not_live)) {
        return {FireOutcome::kLost, not_live};
    }
    switch (signals->DeliverExternalTo(session_id, kChannel, kCancelSignal, content, meta)) {
        case agent::SignalDelivery::kDelivered:
            return {FireOutcome::kDelivered, ""};
        case agent::SignalDelivery::kNoSubscriber:
            return {FireOutcome::kLost, "it ended as the notice arrived"};
        case agent::SignalDelivery::kDropped:
            return {FireOutcome::kLost,
                    "the session refused it: it is ending, or its queue is full"};
        case agent::SignalDelivery::kInvalid:
            break;
    }
    return {FireOutcome::kLost, "the signal was refused"};
}

}  // namespace minimal::scheduler
