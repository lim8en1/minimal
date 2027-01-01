#include "minimal/tools/permission_advisor.hpp"

#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/tools/policy.hpp"

namespace minimal::tools {
namespace {


// kMaxAbandonedAdvisors caps advisor threads launched and not yet exited (a
// normal call returns to zero; an abandoned one stays counted until its thread
// finishes); kMaxAdvisorThreads caps the host's count of them across every
// checker. Past either the advisor is skipped and the human is prompted
// directly, the same fallback an abandoned wait already takes (FallThrough:
// a denial instead when the turn is cancelled).

// An advisor answers ONE invocation; it never mints session grants. A grant is
// blanket ("this binary, any arguments") and is copied into every subagent,
// so an advisor-minted one let a single confident allow of `git status`
// silence the advisor AND the human for `git push --force` for the rest of
// the session -- including in children that were deliberately left without
// the advisor (advisor_inherit: false). Grants are human-minted only
// (ARCHITECTURE.md "Consent scoping").
PermissionResponse WithoutGrants(PermissionResponse answer) {
    answer.granted_keys.clear();
    return answer;
}

// The unit's grants came to cover the ask while the advisor weighed it:
// asking anew, the grant would answer before any advisor is consulted, so
// it answers now, whatever the advisor says.
bool Covered(const PermissionRelease* release) {
    return release != nullptr && release->released();
}

}  // namespace

AdvisedPermissionChecker::AdvisedPermissionChecker(std::shared_ptr<PermissionAdvisor> advisor,
                                                   std::unique_ptr<PermissionChecker> inner,
                                                   std::function<bool()> is_cancelled,
                                                   std::chrono::milliseconds timeout)
    : advisor_(std::move(advisor)),
      inner_(std::move(inner)),
      // A caller-supplied predicate REPLACES the holder's generation. This
      // shape is for callers that own the cancel semantics themselves
      // (checker-level tests); a Session wired through params shares the
      // holder via the other constructor and moves it in Cancel/Terminate.
      cancel_source_(is_cancelled ? std::make_shared<AdvisorCancelSource>(std::move(is_cancelled))
                                  : std::make_shared<AdvisorCancelSource>()),
      timeout_(timeout) {}

AdvisedPermissionChecker::AdvisedPermissionChecker(std::shared_ptr<PermissionAdvisor> advisor,
                                                   std::unique_ptr<PermissionChecker> inner,
                                                   std::shared_ptr<AdvisorCancelSource> cancel_source,
                                                   std::chrono::milliseconds timeout,
                                                   std::shared_ptr<common::InFlight> advisor_threads)
    : advisor_(std::move(advisor)),
      inner_(std::move(inner)),
      cancel_source_(std::move(cancel_source)),
      timeout_(timeout),
      advisor_threads_(std::move(advisor_threads)) {
    if (!cancel_source_) {
        cancel_source_ = std::make_shared<AdvisorCancelSource>();
    }
}

PermissionResponse AdvisedPermissionChecker::FallThrough(const PermissionRequest& request,
                                                         const std::function<bool()>& is_cancelled,
                                                         PermissionRelease* release) {
    // A cancelled turn is not handed to the human. The advisor abstaining (or
    // being abandoned) because of the cancel is the common way here. This is
    // the cheap answer, not the guard: a Cancel can still land after it, and
    // the wire checker's registration refuses a cancelled turn's prompt
    // under the lock the cancel takes (PendingRequests::Register).
    if (is_cancelled()) return PermissionResponse{PermissionDecision::Deny, {}};
    if (release != nullptr) return inner_->check_releasable(request, *release);
    return inner_->check(request);
}

PermissionResponse AdvisedPermissionChecker::check(const PermissionRequest& request) {
    if (timeout_ > std::chrono::milliseconds::zero()) return CheckWithTimeout(request, nullptr);
    return CheckDirect(request, nullptr);
}

PermissionResponse AdvisedPermissionChecker::check_releasable(const PermissionRequest& request,
                                                              PermissionRelease& release) {
    if (timeout_ > std::chrono::milliseconds::zero()) return CheckWithTimeout(request, &release);
    return CheckDirect(request, &release);
}

PermissionResponse AdvisedPermissionChecker::CheckDirect(const PermissionRequest& request,
                                                         PermissionRelease* release) {
    AdvisorContext context{cancel_source_->CheckProbe()};
    try {
        if (auto answer = advisor_->Advise(request, context)) {
            // A turn cancelled while the advisor ran gets the cancelled turn's
            // deny, as the wire prompt answers it -- not the advisor's allow.
            if (context.is_cancelled()) return PermissionResponse{PermissionDecision::Deny, {}};
            if (Covered(release)) return PermissionResponse{PermissionDecision::Allow, {}};
            common::DefaultLogger().info(
                "permission advisor answered {} for tool '{}'",
                answer->decision == PermissionDecision::Allow ? "allow" : "deny",
                request.tool_name);
            return WithoutGrants(std::move(*answer));
        }
    } catch (const std::exception& e) {
        common::DefaultLogger().warn(
            "permission advisor threw for tool '{}'; falling through to the wire prompt ({})",
            request.tool_name, e.what());
    } catch (...) {
        common::DefaultLogger().warn(
            "permission advisor threw an unknown exception for tool '{}'; falling through to the "
            "wire prompt",
            request.tool_name);
    }
    return FallThrough(request, context.is_cancelled, release);
}

PermissionResponse AdvisedPermissionChecker::CheckWithTimeout(const PermissionRequest& request,
                                                              PermissionRelease* release) {
    // Already-counted threads (launched, not yet exited) are the ceiling's
    // subject. Past it, spawning yet another thread for an advisor that
    // wedges every call is waste with a side of unbounded accumulation: fall
    // straight through to the wire prompt.
    if (abandoned_count_->load(std::memory_order_relaxed) >= kMaxAbandonedAdvisors) {
        common::DefaultLogger().warn(
            "permission advisor has {} abandoned threads in flight; skipping it for tool '{}'",
            abandoned_count_->load(std::memory_order_relaxed), request.tool_name);
        return FallThrough(request, cancel_source_->CheckProbe(), release);
    }
    // Held BEFORE the ceiling is read, so checkers racing here each count
    // the others: a check-then-take let all of them pass the same reading.
    common::InFlight::Hold hold(advisor_threads_);
    if (const std::size_t in_flight = advisor_threads_ ? advisor_threads_->count() : 0;
        in_flight > kMaxAdvisorThreads) {
        hold.Release();
        common::DefaultLogger().warn(
            "permission advisors have {} threads in flight across sessions; skipping the advisor "
            "for tool '{}'",
            in_flight - 1, request.tool_name);
        return FallThrough(request, cancel_source_->CheckProbe(), release);
    }
    // Advise runs on its own thread so a plugin that ignores the cancellation
    // contract cannot wedge the session worker -- and through it Terminate(),
    // the reaper and process shutdown. The wait polls the cancel source in
    // slices: a cancel abandons the wait immediately, before the budget is
    // spent. The abandoned thread is detached and self-contained -- owned
    // copies of the advisor, this check's cancel probe and REQUEST (by value: the
    // caller's reference dies when check returns), never `this` -- so its
    // eventual answer or exception is simply discarded.
    //
    // abandoned_count_ counts each thread from LAUNCH to its eventual exit:
    // incremented right after the thread starts (program order, so the count
    // is exact by the time this function returns on every path), decremented
    // by the task's guard on every exit. Normal completions cancel their own
    // increment (net zero, no drift); only threads abandoned mid-flight stay
    // counted. The earlier shape (increment at abandon, decrement on every
    // exit) drifted the shared counter negative on the normal path, and each
    // drifted decrement then offset a real abandoned increment -- the ceiling
    // leaked.
    auto advisor = advisor_;
    // One probe for the whole check, the abandoned thread's copy included:
    // it stays cancelled once this turn is, whatever turn comes next.
    const std::function<bool()> is_cancelled = cancel_source_->CheckProbe();
    auto abandoned_count = abandoned_count_;
    std::packaged_task<std::optional<PermissionResponse>()> task(
        [advisor, is_cancelled, abandoned_count, request = request] {
            struct Decrement {
                std::atomic<int>* count;
                ~Decrement() { count->fetch_sub(1, std::memory_order_relaxed); }
            } decrement{abandoned_count.get()};
            return advisor->Advise(request, AdvisorContext{is_cancelled});
        });
    std::future<std::optional<PermissionResponse>> future = task.get_future();
    // Counted BEFORE the thread exists: incrementing after construction let
    // the new thread finish and run its Decrement guard before this line ever
    // ran, transiently driving the shared atomic negative for anything
    // sampling in_flight_advisors() concurrently (nothing was actually broken
    // by it, but it made every such reading a false alarm). Incrementing
    // first closes that window; the catch below still keeps "construction
    // throws -> nothing was counted" true, so a resource-exhaustion failure
    // here still cannot leak the count upward.
    abandoned_count_->fetch_add(1, std::memory_order_relaxed);
    std::thread worker;
    try {
        // In the host's count from before the thread exists to its very last
        // act: the task -- the advisor, its answer, every capture -- is
        // released first, since a capture's release can run plugin code (the
        // advisor's destructor, once its registry is gone). An abandoned
        // thread runs plugin code to the end of its Advise, and the exit
        // waits for it before the plugins stop
        // (PermissionAdvisorRegistry::WaitForAdvisorThreads).
        auto boxed = std::make_unique<decltype(task)>(std::move(task));
        worker = std::thread([boxed = std::move(boxed), hold = std::move(hold)]() mutable {
            (*boxed)();
            boxed.reset();
            hold.Release();
        });
    } catch (...) {
        abandoned_count_->fetch_sub(1, std::memory_order_relaxed);
        throw;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    for (;;) {
        if (future.wait_for(common::kCancelPollSlice) == std::future_status::ready) break;
        // Each detach below leaves the thread to the host's count (above):
        // the exit waits for it before the plugins stop.
        if (is_cancelled()) {
            worker.detach();
            common::DefaultLogger().warn(
                "permission advisor still running at cancellation for tool '{}'; abandoning it "
                "and denying the cancelled turn's call",
                request.tool_name);
            return FallThrough(request, is_cancelled, release);
        }
        if (Covered(release)) {
            worker.detach();   // its answer no longer decides anything
            return PermissionResponse{PermissionDecision::Allow, {}};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            worker.detach();
            common::DefaultLogger().warn(
                "permission advisor timed out after {}ms for tool '{}'; falling through to the "
                "wire prompt",
                std::chrono::duration_cast<std::chrono::milliseconds>(timeout_).count(),
                request.tool_name);
            return FallThrough(request, is_cancelled, release);
        }
    }
    worker.join();

    try {
        if (auto answer = future.get()) {
            // Answered inside the last poll slice, after a cancel: see CheckDirect.
            if (is_cancelled()) return PermissionResponse{PermissionDecision::Deny, {}};
            if (Covered(release)) return PermissionResponse{PermissionDecision::Allow, {}};
            common::DefaultLogger().info(
                "permission advisor answered {} for tool '{}'",
                answer->decision == PermissionDecision::Allow ? "allow" : "deny",
                request.tool_name);
            return WithoutGrants(std::move(*answer));
        }
    } catch (const std::exception& e) {
        common::DefaultLogger().warn(
            "permission advisor threw for tool '{}'; falling through to the wire prompt ({})",
            request.tool_name, e.what());
    } catch (...) {
        common::DefaultLogger().warn(
            "permission advisor threw an unknown exception for tool '{}'; falling through to the "
            "wire prompt",
            request.tool_name);
    }
    return FallThrough(request, is_cancelled, release);
}

void PermissionAdvisorRegistry::Register(std::shared_ptr<PermissionAdvisor> advisor) {
    if (attribution_.empty()) {
        // Core itself never registers an advisor; reaching here means a plugin
        // registered outside a loader attribution window, which would leave the
        // advisor unnameable from settings.json's permissions.advisor. Refuse rather than mis-attribute.
        common::DefaultLogger().warn(
            "permission advisor registered outside an attribution window; refused");
        return;
    }
    const std::string name = attribution_;
    if (advisors_.count(name) != 0) {
        common::DefaultLogger().warn(
            "plugin '{}' registered a second permission advisor; the first stays in force", name);
        return;
    }
    advisors_.emplace(name, std::move(advisor));
    attributions_.push_back(Attribution{name});
}

void PermissionAdvisorRegistry::RemoveByAttribution(std::string plugin_name) {
    advisors_.erase(plugin_name);
    std::erase_if(attributions_,
                  [&](const Attribution& entry) { return entry.plugin_name == plugin_name; });
}

std::shared_ptr<PermissionAdvisor> PermissionAdvisorRegistry::Find(
    std::string_view plugin_name) const {
    auto it = advisors_.find(std::string(plugin_name));
    return it == advisors_.end() ? nullptr : it->second;
}

}  // namespace minimal::tools
