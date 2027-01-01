#include "minimal/agent/tool_source_activation.hpp"

#include <exception>
#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace minimal::agent {
namespace {

struct Outcome {
    bool up = false;
    std::string error;
};

struct Pending {
    std::string source_name;
    std::string member;
    std::shared_future<Outcome> result;
    std::string reconnect_hint;  // the source's, for the failure message
};

}  // namespace

ToolSourceActivation ActivateToolSources(
    const std::map<std::string, std::vector<std::string>>& tool_sources,
    const tools::ToolSourceRegistry* sources, std::chrono::steady_clock::duration budget) {
    // Taken first: the budget is shared by the whole activation, the plugin
    // calls and thread starts of the launch below included.
    const auto deadline = std::chrono::steady_clock::now() + budget;
    ToolSourceActivation activation;
    std::vector<Pending> pending;
    for (const auto& [source_name, members] : tool_sources) {
        const std::shared_ptr<tools::ToolSource> source =
            sources != nullptr ? sources->Find(source_name) : nullptr;
        for (const auto& member : members) {
            auto promise = std::make_shared<std::promise<Outcome>>();
            const auto fail_now = [&](std::string error) {
                Outcome outcome;
                outcome.error = std::move(error);
                promise->set_value(std::move(outcome));
            };
            // The hint and the group are plugin code too, and a throw from
            // either is this member's failure, never the session's: it
            // would leave RefreshToolSources on the worker.
            std::string hint;
            if (source != nullptr) {
                try {
                    hint = source->ReconnectHint(member);
                } catch (...) {
                    hint.clear();
                }
            }
            pending.push_back({source_name, member, promise->get_future().share(), hint});
            if (source == nullptr) {
                fail_now("tool source '" + source_name +
                         "' is not available (no loaded plugin provides it)");
                continue;
            }
            // Active whatever the outcome below: a member that is down now
            // fills its group when it comes up (a late connect, a reconnect),
            // and the session sees it on its next request.
            try {
                activation.groups.push_back(source->GroupOf(member));
            } catch (...) {
                fail_now("tool source '" + source_name + "' threw naming its group");
                continue;
            }
            // Detached: a member past the deadline must not block the session,
            // and the thread owns everything it touches (source + promise).
            // A thread that cannot start fails its member, as a throw would.
            // Safe into the exit: past Activate it touches no global and logs
            // nothing (a promise, owned copies), and Activate is the plugin's
            // own code, which its minimal_plugin_shutdown waits for
            // (ToolSource::Activate). The source it holds stays alive with it.
            const auto activate = [source, member, source_name, promise] {
                Outcome outcome;
                try {
                    outcome.up = source->Activate(member, outcome.error);
                } catch (const std::exception& e) {
                    outcome.up = false;
                    outcome.error = e.what();
                } catch (...) {
                    outcome.up = false;
                    outcome.error = "tool source '" + source_name + "' threw";
                }
                promise->set_value(std::move(outcome));
            };
            try {
                std::thread(activate).detach();
            } catch (const std::exception& e) {
                fail_now("tool source '" + source_name + "' could not start: " + e.what());
            }
        }
    }

    for (auto& entry : pending) {
        std::string error;
        if (entry.result.wait_until(deadline) == std::future_status::ready) {
            const Outcome& outcome = entry.result.get();
            if (outcome.up) continue;
            // A source that refuses without a reason still gets a message:
            // a bare member name tells the user nothing.
            error = outcome.error.empty() ? "did not come up (its source gave no reason)"
                                          : outcome.error;
        } else {
            // In ms under a second: whole seconds would say "within 0s".
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(budget);
            const std::string within =
                ms < std::chrono::seconds(1)
                    ? std::to_string(ms.count()) + "ms"
                    : std::to_string(std::chrono::duration_cast<std::chrono::seconds>(ms).count()) +
                          "s";
            error = "did not become ready within " + within + "; its tools appear once it does";
        }
        if (!entry.reconnect_hint.empty()) error += " (" + entry.reconnect_hint + ")";
        activation.failures.push_back({entry.source_name, entry.member, std::move(error)});
    }
    return activation;
}

}  // namespace minimal::agent
