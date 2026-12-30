#pragma once

// Fluid model metadata (ARCHITECTURE.md "Model discovery"): what follows a
// change to the model catalog while the server runs. A refresh completes in
// the background -- a listing published, a metadata catalog's data
// replaced, a price list fetched -- and the watch, on one worker thread:
//   1. after a model-metadata fetch ended (core.pending_tasks,
//      PendingTaskKind::kModelMetadata), asks the metadata catalogs again
//      about the static models they answered, and fills the listings this
//      process fetched while a catalog had no data (ProvidersConfig::
//      ReconsultMetadata): what was fetched may have changed their answers;
//   2. builds the model list ListModels would answer and, when it differs
//      from the last one, moves the catalog generation -- which every
//      client's Presence stream carries, so an open picker fetches the list
//      again (one small number, not the list: a client that cares re-fetches);
//   3. asks every live session to take its model's new limits
//      (Session::RefreshModel), which it does at its next turn boundary.
//
// Signals arriving during a pass coalesce into one more pass. The signal is
// shared with the hooks that raise it (the catalog's changed hook, the task
// registry's end listener), so a hook that outlives the watch -- a refresh
// thread still ending its tasks during teardown -- signals nobody, never a
// destroyed object.
//
// Nothing here fetches a listing, and the metadata catalogs are asked only
// about the models this process asked them about before (ReconsultMetadata;
// a listing read from the discovery cache is not filled here): a headless
// run, whose sessions never ask a catalog, has none, so its tasks ending
// (the price list at start) cost it nothing. A catalog asked may still
// start its own due refresh in the background, as any lookup would.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::agent {
class AgentPresetRegistry;
class SessionRegistry;
}  // namespace minimal::agent

namespace minimal::rpc {

// What ListModels answers: every model ref the catalog lists now (static and
// cached-discovered, sorted), each with the window and wire id built for it
// -- what is built, never a resolve, so never a fetch -- and the default.
v1::ListModelsResponse BuildModelList(const agent::AgentPresetRegistry& presets);

class CatalogWatch {
public:
    // Both borrowed, and must outlive the watch (or its Stop()).
    CatalogWatch(const agent::AgentPresetRegistry& presets, agent::SessionRegistry& sessions);
    ~CatalogWatch();  // Stop()

    CatalogWatch(const CatalogWatch&) = delete;
    CatalogWatch& operator=(const CatalogWatch&) = delete;

    // For ProvidersConfig::SetChangedHook: the catalog's answers may have
    // changed. Any thread; never blocks.
    std::function<void()> ChangedHook() const;
    // For PendingTasks::SetEndListener: a model-metadata fetch ending is a
    // change too, and the next pass re-asks the metadata catalogs first.
    // Other kinds are ignored. Any thread; never blocks.
    lifetime::PendingTasks::EndListener EndListener() const;

    // Moves each time a pass found the model list changed. Any thread.
    std::uint64_t generation() const;

    // Blocks until every pass signalled so far has run, or `wait` passed;
    // true when settled. Tests only: production never waits on the watch.
    bool WaitSettledForTesting(std::chrono::milliseconds wait) const;

    // Ends the worker after the pass in progress; later signals are
    // dropped. Idempotent.
    void Stop();

private:
    struct Signal;
    void Run();
    void Pass(bool reconsult);

    const agent::AgentPresetRegistry& presets_;
    agent::SessionRegistry& sessions_;
    std::shared_ptr<Signal> signal_;
    // Worker-only: the list the last pass saw.
    std::string last_list_;
    std::thread worker_;
    std::once_flag joined_;  // Stop() from more than one thread joins once
};

}  // namespace minimal::rpc
