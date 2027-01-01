#pragma once

// The FireTarget the plugin fires through: core.signals delivers the prompt
// into its session, and core.session_support reopens a session the reaper
// closed.
//
// The prompt is a signal on this plugin's own channel, "scheduler" (signal
// "prompt"), addressed to the one session that set it
// (SignalService::DeliverExternalTo). So it reaches the model in the
// router's provenance frame -- <signal source="scheduler" signal="prompt"
// schedule="sch-3">, a late one's with due="...", its body escaped -- and
// takes the path every signal takes: the session's injection queue, read
// between model rounds of a turn in flight, or waking an idle session for a
// turn of its own (a signal is user text: it wakes whatever background_wake
// says). The plugin
// subscribes the session to the channel right before it delivers, which is
// a no-op once it is: the router delivers only what a session subscribed to,
// and a child or a reopened session holds nothing it was not given.
//
// The person's /unschedule is told the same way, as signal "cancelled" --
// into a live session only. Like any signal it wakes an idle one: the
// signal path has no delivery that waits for the next turn, and a session
// told nothing goes on believing the schedule pending (its model, asked,
// says so). A session the reaper closed is not reopened for it.

#include <map>
#include <string>

#include "scheduler.hpp"

namespace minimal::plugins {
class ServiceRegistry;
}

namespace minimal::scheduler {

inline constexpr const char* kChannel = "scheduler";
inline constexpr const char* kSignal = "prompt";
inline constexpr const char* kSelector = "scheduler/prompt";
inline constexpr const char* kCancelSignal = "cancelled";
inline constexpr const char* kCancelSelector = "scheduler/cancelled";

class SessionFireTarget final : public FireTarget {
public:
    // `services` borrowed, process lifetime; resolved at each fire. False
    // `channel_registered`: the channel could not be registered, and every
    // fire is lost (the plugin said why at startup).
    SessionFireTarget(const plugins::ServiceRegistry* services, bool channel_registered)
        : services_(services), channel_registered_(channel_registered) {}

    FireResult Fire(const std::string& session_id, const std::string& content,
                    const std::map<std::string, std::string>& meta) override;
    FireResult NotifyCancelled(const std::string& session_id, const std::string& content,
                               const std::map<std::string, std::string>& meta) override;

private:
    const plugins::ServiceRegistry* services_;
    bool channel_registered_;
};

}  // namespace minimal::scheduler
