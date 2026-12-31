#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "minimal/common/in_flight.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/config/advisor_policy.hpp"

namespace minimal::tools {

// Delivered alongside the request rather than living on PermissionRequest:
// the request is a plain proto-adjacent value (it crosses wire conversion),
// and a std::function member would pollute it. An advisor backed by something
// that can hang (an LLM judge, a remote policy service) must poll this and
// return promptly on cancellation -- the same blocking-safe-but-cancel-aware
// contract every component on the session worker already carries.
struct AdvisorContext {
    std::function<bool()> is_cancelled;
};

// Cancellation reaches an advisor through this holder, because the producer of
// the checker and the owner of the cancel predicate are different objects: the
// params producer composes the advised checker BEFORE the Session exists, but
// only the Session knows when its turn is cancelled or it is terminating. The
// producer creates the source and hands the same shared_ptr to the checker and
// to SessionParams; the Session calls Cancel() from Cancel()/Terminate() and
// BeginTurn() when its worker pops a turn.
//
// A GENERATION, read per check. Each check takes CheckProbe() once, which
// remembers the generation its turn began at and answers "cancelled" once the
// generation moved past it -- for good, whatever turn comes next. A shared
// flag cleared at every pop was not enough: a cancel-abandoned advise thread
// polled it, the next turn's pop cleared it, and the abandoned thread ran on
// as if uncancelled (holding a kMaxAbandonedAdvisors slot meanwhile). The
// probe is sticky for its own check only, so a cancel never leaks into the
// next turn's checks either.
//
// The shared state is also the LIFETIME story. When the budget expires or a
// cancel abandons the wait, the advise thread is DETACHED and keeps running --
// it may poll its probe long after the Session, the checker and the channels
// are destroyed. The probe therefore captures this shared state and nothing
// else: the abandoned thread's copy keeps it alive for exactly as long as any
// poller exists, and "session is gone" degrades to what the generation last
// said (Terminate moves it; a session destroyed without either leaves it, the
// harmless direction -- the poll then costs the advisor nothing but its own
// contract). An earlier draft installed `[this] { return IsCancelled(); }`:
// the shared_ptr kept the HOLDER alive, not the Session it pointed at, so
// every poll after teardown was a use-after-free.
class AdvisorCancelSource {
public:
    AdvisorCancelSource() = default;
    // A fixed predicate in place of the generation, for a caller that owns the
    // cancel semantics itself (checker-level tests). Cancel/BeginTurn are then
    // inert.
    explicit AdvisorCancelSource(std::function<bool()> is_cancelled)
        : fixed_(std::move(is_cancelled)) {}

    // The Session's side. Cancel ends every check running or begun in the
    // current turn (from Terminate as well: a turn that still begins after it
    // is stopped by the session's own cancel state, terminated folded in);
    // BeginTurn starts the next turn's checks uncancelled. Any thread.
    void Cancel() { state_->generation.fetch_add(1, std::memory_order_acq_rel); }
    void BeginTurn() {
        state_->turn_base.store(state_->generation.load(std::memory_order_acquire),
                                std::memory_order_release);
    }

    // The checker's side: the predicate ONE check polls, sticky once true.
    std::function<bool()> CheckProbe() const {
        if (fixed_) return fixed_;
        return [state = state_, base = state_->turn_base.load(std::memory_order_acquire)] {
            return state->generation.load(std::memory_order_acquire) != base;
        };
    }

private:
    struct State {
        std::atomic<std::uint64_t> generation{0};
        std::atomic<std::uint64_t> turn_base{0};
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
    std::function<bool()> fixed_;
};

// Answers an Ask automatically, or abstains. nullopt falls through to the
// inner checker -- the wire checker, i.e. the human. An advisor therefore
// narrows what reaches a person; it can never widen what runs, because
// everything below it (mode lattice, precedence chains, run modes,
// grant filtering) is enforced by ToolExecutor before the checker is ever
// consulted. See docs/EXTENSIBILITY.md §3.
//
// Thread safety: one registered advisor is shared by every session and the
// subagents they spawn, so Advise is called concurrently from many session
// workers, and from advise threads a timeout or cancel abandoned (detached,
// still running). An implementation guards whatever state it keeps.
class PermissionAdvisor {
public:
    virtual ~PermissionAdvisor() = default;
    virtual std::optional<PermissionResponse> Advise(const PermissionRequest& request,
                                                     const AdvisorContext& context) = 0;
};

// Composition, not replacement: ToolExecutor still sees exactly one
// PermissionChecker. Owns the inner checker so the advised decoration carries
// the wire checker's lifetime -- the two are created and destroyed together at
// session setup.
class AdvisedPermissionChecker : public PermissionChecker {
public:
    // Owns its cancel source; use when the holder need not be shared (tests).
    // On either constructor, timeout <= 0 disables the budget: Advise runs
    // synchronously, bounded only by the cancellation contract. Tests use
    // it, and so does an operator who sets the advisor timeout to 0
    // (accepting that a wedged advisor holds the call until it is cancelled).
    AdvisedPermissionChecker(std::shared_ptr<PermissionAdvisor> advisor,
                             std::unique_ptr<PermissionChecker> inner,
                             std::function<bool()> is_cancelled,
                             std::chrono::milliseconds timeout = config::kDefaultAdvisorTimeout);
    // Shares the holder with the Session, whose Cancel/Terminate move it.
    // `advisor_threads` is the host's count of advise threads (the registry's,
    // PermissionAdvisorRegistry::advisor_threads): each one is in it from its
    // launch to its last act, so the exit can wait for an abandoned one before
    // the plugins stop. Null: counted only here (tests).
    AdvisedPermissionChecker(std::shared_ptr<PermissionAdvisor> advisor,
                             std::unique_ptr<PermissionChecker> inner,
                             std::shared_ptr<AdvisorCancelSource> cancel_source,
                             std::chrono::milliseconds timeout = config::kDefaultAdvisorTimeout,
                             std::shared_ptr<common::InFlight> advisor_threads = nullptr);

    // try advisor; abstain (nullopt) or throw both fall through to the inner
    // checker -- one plugin's failure is not a lost turn -- unless the turn
    // is cancelled, which is a denial (FallThrough). An advisor's answer
    // decides THIS invocation only: its granted_keys are discarded here, so no
    // advisor can mint a session grant (grants are blanket and human-minted
    // by definition). The inner checker's -- the
    // human's -- grants pass through to ToolExecutor's disclosure filter.
    //
    // With a positive timeout, Advise runs on its own thread and the wait
    // polls the cancel source: a wedged advisor (one that ignores the
    // cancellation contract) costs this check its budget -- then the human is
    // prompted -- never the session worker, and through it Terminate, the
    // reaper and process shutdown. An abandoned advisor thread is detached and
    // self-contained (owned copies, no `this`); its discarded answer is
    // harmless, and the host's count of it (`advisor_threads`) lets the exit
    // wait for it before the plugins stop. Cancellation abandons the wait immediately, before the budget
    // is spent, and denies: a cancelled turn's call never reaches the human.
    PermissionResponse check(const PermissionRequest& request) override;
    // check(), releasable: once `release` says the unit's grants cover the
    // ask, the answer is an allow -- the advisor's wait abandoned or its
    // answer set aside, the human's wait ended -- as asking anew, with the
    // grant held, would answer before any advisor.
    PermissionResponse check_releasable(const PermissionRequest& request,
                                        PermissionRelease& release) override;

    // Diagnostic/test seam: advisor threads launched and not yet exited. The
    // normal path returns to zero after every call -- a negative reading or a
    // rising one across normal completions means the launch/exit accounting
    // broke (that drift once quietly defeated kMaxAbandonedAdvisors).
    int in_flight_advisors() const {
        return abandoned_count_->load(std::memory_order_relaxed);
    }

private:
    // inner_->check (releasable through `release`, when given), unless this
    // check's turn is cancelled: then a denial.
    PermissionResponse FallThrough(const PermissionRequest& request,
                                   const std::function<bool()>& is_cancelled,
                                   PermissionRelease* release);

    PermissionResponse CheckDirect(const PermissionRequest& request, PermissionRelease* release);
    PermissionResponse CheckWithTimeout(const PermissionRequest& request,
                                        PermissionRelease* release);

    std::shared_ptr<PermissionAdvisor> advisor_;
    std::unique_ptr<PermissionChecker> inner_;
    std::shared_ptr<AdvisorCancelSource> cancel_source_;
    std::chrono::milliseconds timeout_;
    // Advisor threads launched and not yet exited: incremented at launch,
    // decremented by the thread itself on completion, however long an
    // abandoned (detached, still running) one outlives the checker. Normal
    // completions net zero, so the count accumulates only while threads are
    // abandoned -- which is what kMaxAbandonedAdvisors bounds. See
    // permission_advisor.cpp.
    std::shared_ptr<std::atomic<int>> abandoned_count_ =
        std::make_shared<std::atomic<int>>(0);
    std::shared_ptr<common::InFlight> advisor_threads_;
};

// Keyed by plugin name; permissions.json's "advisor" field selects one by that
// name. At most one advisor per plugin: a second registration from the same
// plugin is refused with a warning and the first stays in force (a plugin
// registering twice is a plugin bug, not a configuration choice).
//
// Attribution follows the ToolRegistry window pattern: the loader opens a
// scoped window around each plugin's registration callback so registrations
// arriving inside it are stamped with that plugin's name. Deliberately not
// thread-safe during registration, which is single-threaded at startup; Find()
// is read-only afterwards and safe to call from any session-creation path.
class PermissionAdvisorRegistry {
public:
    void SetAttribution(std::string plugin_name) { attribution_ = std::move(plugin_name); }
    void ClearAttribution() { attribution_.clear(); }

    void Register(std::shared_ptr<PermissionAdvisor> advisor);

    // Null when no plugin of that name registered an advisor -- a disabled
    // plugin is a runtime condition, not an error. The startup sanity check
    // turns a configured name that resolves to nothing into a warning.
    std::shared_ptr<PermissionAdvisor> Find(std::string_view plugin_name) const;
    bool Has(std::string_view plugin_name) const { return advisors_.count(std::string(plugin_name)) != 0; }

    struct Attribution {
        std::string plugin_name;
    };
    const std::vector<Attribution>& attributions() const { return attributions_; }

    // Rollback for a plugin whose registration hook threw (startup only).
    void RemoveByAttribution(std::string plugin_name);

    // The advise threads of every checker composed with an advisor found here,
    // each counted from its launch to its last act (AdvisedPermissionChecker).
    // One a check abandoned runs plugin code on: the advisor's own state, the
    // loggers it writes through. The host waits for them (WaitForAdvisorThreads)
    // before any plugin's minimal_plugin_shutdown, once every session has
    // ended -- which cancels each one's probe, so an advisor keeping the
    // cancellation contract returns within kAdvisorWindDownCeiling.
    const std::shared_ptr<common::InFlight>& advisor_threads() const { return advisor_threads_; }
    // False when an advise thread is still running at `bound`.
    bool WaitForAdvisorThreads(std::chrono::milliseconds bound) {
        return advisor_threads_->WaitIdle(bound);
    }

private:
    std::shared_ptr<common::InFlight> advisor_threads_ = std::make_shared<common::InFlight>();
    std::unordered_map<std::string, std::shared_ptr<PermissionAdvisor>> advisors_;
    std::string attribution_;
    std::vector<Attribution> attributions_;
};

}  // namespace minimal::tools
