#pragma once

// auto-naming -- names a session after its first turn, and a run group after
// its first member's, via the LLM.
//
// The ARCHITECTURE.md "Session naming, layered" second layer: the free default
// (first user text, truncated) is always there; this plugin replaces it with a
// generated title once, asynchronously, after turn 1. A run group's public
// name (a slug people type) never changes; what this gives a group is a
// display title, made from its first member's first message, once. Everything
// it needs from core reaches it through ONE seam -- SessionSupportService,
// core's provided service (session_support_service.hpp), resolved via
// ServiceRegistry::Find. The database is authoritative; the plugin holds only
// one-shot sets.
//
// SHIPPED DISABLED (bundled provenance, DISABLED_BY_DEFAULT in its build):
// its whole job is to spend the user's tokens on its own initiative. Enable it
// with one plugins.json edit.

#include <atomic>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/common/event_queue.hpp"
#include "minimal/common/live_value.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "policy.hpp"

namespace minimal::auto_naming {

// Parsed from plugins.d/auto-naming.json like every bundled plugin's settings:
// a missing key takes its default; an unknown key or a bad value is refused,
// naming the field (the plugin does not load until it is fixed).
struct AutoNamingConfig {
    // "<provider>/<model>" override. Empty = the session's own model, which is
    // the default: the operator already chose it, and no second connection is
    // constructed for a title. Set it to a small model to spend less.
    std::string model;
    // A reasoning model spends hidden tokens before any visible text; too low a
    // cap yields an empty reply (GenerateTitle warns when that happens).
    int max_tokens = kDefaultMaxTokens;
    // The first user message is truncated to this before it is sent. A prompt
    // can carry inlined @-mention file content; only enough to title by is needed.
    int input_char_budget = kDefaultInputCharBudget;
    std::string prompt;  // empty = the default below
};

AutoNamingConfig ParseAutoNamingConfig(const nlohmann::json& config);

// The default instruction when the config names no prompt override.
std::string_view DefaultPrompt();

// Turns raw model output into a tab-label-shaped title: trimmed, control bytes
// dropped, whitespace-collapsed, stripped of the decoration models add anyway
// (wrapping quotes/markdown, a "Title:" label, a trailing period), capped at
// the 60 code points the free default uses. Empty input yields an empty
// string (caller keeps the default).
std::string CleanTitle(std::string_view text);

// One session, one title; one group, one title. OnTurnCompleted runs on the
// observer registry's single dispatch thread: it filters and enqueues a
// session id, nothing more. ONE owned worker thread does the rest -- resolve
// through the support service, read the first user text, call the provider,
// rename; then the session's group, if it has no title yet -- so the
// dispatcher (shared with every other observer) never waits on a provider.
//
// Resolving on the worker is safe after the session is gone: SessionSupport
// falls back to the database row for a session already erased from the
// registry (a one-shot headless turn terminates the instant it completes).
//
// Shutdown: the destructor drops queued jobs and joins the worker, so at most
// one in-flight provider call delays it. The host releases observers
// (SessionObserverRegistry::Shutdown) while the support service is still
// alive, which is what makes that join safe.
class AutoNamingObserver final : public agent::SessionObserver {
public:
    // Reads `config` once per job: a reconfigure swaps it under a running
    // server.
    AutoNamingObserver(std::shared_ptr<const common::LiveValue<AutoNamingConfig>> config,
                       plugins::ServiceRegistry* services, common::Logger& logger);
    // A fixed configuration (tests).
    AutoNamingObserver(AutoNamingConfig config, plugins::ServiceRegistry* services,
                       common::Logger& logger);
    ~AutoNamingObserver() override;

    AutoNamingObserver(const AutoNamingObserver&) = delete;
    AutoNamingObserver& operator=(const AutoNamingObserver&) = delete;

    void OnTurnCompleted(const agent::SessionInfo& info,
                         const agent::TurnSummary& summary) override;
    // Releases the one-shot entry. Hygiene rather than leak control: a
    // resumed session's turns never start at seq 0, so it is never retitled.
    void OnSessionEnded(const agent::SessionInfo& info) override;

    // The worker's job body, synchronous -- also the testing seam, so tests
    // drive exactly the production path. Never throws; every failure keeps the
    // default name (and leaves the group untitled).
    void ProcessJob(const std::string& session_id);

    // The destructor's first step alone (no join): a test then releases the
    // in-flight call knowing the stop was seen first. Only on an observer
    // about to be destroyed: the worker exits at its next job, and the queue
    // is not closed, so later titles would wait undrained.
    void RequestStopForTesting() { stopping_.store(true, std::memory_order_release); }

    // Call the provider and clean the output: the title, or "" when the model
    // gave nothing usable. `subject` names what is titled in the log
    // ("session <id>"). Provider errors propagate; ProcessJob is the
    // catch-all.
    static std::string GenerateTitle(const AutoNamingConfig& config, common::Logger& logger,
                                     llm::LlmProvider& provider, const std::string& model,
                                     const std::string& subject, const std::string& first_text);

private:
    void RunWorker();
    // A title for `session_id` from its first user message, through the
    // configured model or the session's own: "" when there is no text, no
    // model, or no usable reply. Provider errors propagate.
    static std::string TitleFor(const AutoNamingConfig& config, common::Logger& logger,
                                agent::SessionSupportService& support,
                                const std::string& session_id);
    // The session's group, after the session's own title: `session_title` is
    // that title ("" if none came), reused when the session is the group's
    // first member -- the same message to the same model, so one call, not
    // two.
    void NameGroup(const AutoNamingConfig& config, agent::SessionSupportService& support,
                   const std::string& session_id, const std::string& session_title);

    const std::shared_ptr<const common::LiveValue<AutoNamingConfig>> config_;
    plugins::ServiceRegistry* const services_;  // null = no seam; degrade
    common::Logger& logger_;
    // Touched only on the observer registry's dispatch thread.
    std::unordered_set<std::string> titled_;
    // Groups this process has tried to title, touched only on the worker: a
    // failed try is not repeated for each new member (they would fail the
    // same way, at a call each). The database's own guard is what makes a
    // title once-only; this only saves calls, so it is forgotten wholesale
    // past kGroupMemory entries.
    std::unordered_set<std::string> tried_groups_;
    std::atomic<bool> stopping_{false};
    common::EventQueue<std::string> jobs_;
    std::thread worker_;  // last: started once everything above exists
};

}  // namespace minimal::auto_naming
