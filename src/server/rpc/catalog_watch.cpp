#include "minimal/rpc/catalog_watch.hpp"

#include <atomic>
#include <condition_variable>
#include <exception>
#include <utility>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/providers_config.hpp"

namespace minimal::rpc {

v1::ListModelsResponse BuildModelList(const agent::AgentPresetRegistry& presets) {
    v1::ListModelsResponse response;
    const auto& providers = presets.providers();
    // ModelRefs is static ∪ cached-discovered, mutex-guarded, sorted ascending.
    // Peek per ref for the context window: what is built already, never a
    // resolve -- a resolve can fetch a catalog (a static twin of a cold
    // discover entry) or ask the metadata catalog, and a listing does
    // neither.
    const auto refs = providers.ModelRefs();
    if (const auto fallback = presets.ListedDefaultModel(refs)) {
        response.set_default_model(fallback->str());
    }
    for (const auto& ref_text : refs) {
        auto* proto_model = response.add_models();
        proto_model->set_ref(ref_text);
        if (const auto parsed = config::SplitModelRef(ref_text)) {
            if (const auto model = providers.Peek(*parsed)) {
                if (model->context_window_tokens) {
                    proto_model->set_context_window_tokens(*model->context_window_tokens);
                }
                proto_model->set_model_name(model->provider.model_name);
            }
        }
    }
    return response;
}

struct CatalogWatch::Signal {
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    bool changed = false;    // a pass is owed
    bool reconsult = false;  // ...and it asks the metadata catalogs again first
    bool stopping = false;
    std::uint64_t raised = 0;   // signals taken so far
    std::uint64_t settled = 0;  // the signals finished passes covered
    std::atomic<std::uint64_t> generation{0};

    void Raise(bool metadata) {
        {
            const std::lock_guard lock(mutex);
            if (stopping) return;
            changed = true;
            reconsult = reconsult || metadata;
            ++raised;
        }
        cv.notify_all();
    }
};

CatalogWatch::CatalogWatch(const agent::AgentPresetRegistry& presets,
                           agent::SessionRegistry& sessions)
    : presets_(presets),
      sessions_(sessions),
      signal_(std::make_shared<Signal>()),
      // The list as it stands when the server starts serving: what the first
      // client's first listing gets. A change is measured from here.
      last_list_(BuildModelList(presets).SerializeAsString()) {
    worker_ = std::thread([this] { Run(); });
}

CatalogWatch::~CatalogWatch() { Stop(); }

std::function<void()> CatalogWatch::ChangedHook() const {
    return [signal = signal_] { signal->Raise(/*metadata=*/false); };
}

lifetime::PendingTasks::EndListener CatalogWatch::EndListener() const {
    return [signal = signal_](lifetime::PendingTaskKind kind) {
        if (kind == lifetime::PendingTaskKind::kModelMetadata) signal->Raise(/*metadata=*/true);
    };
}

std::uint64_t CatalogWatch::generation() const {
    return signal_->generation.load(std::memory_order_acquire);
}

bool CatalogWatch::WaitSettledForTesting(std::chrono::milliseconds wait) const {
    std::unique_lock lock(signal_->mutex);
    return signal_->cv.wait_for(lock, wait, [this] {
        return signal_->stopping || signal_->settled == signal_->raised;
    });
}

void CatalogWatch::Stop() {
    {
        const std::lock_guard lock(signal_->mutex);
        signal_->stopping = true;
    }
    signal_->cv.notify_all();
    std::call_once(joined_, [this] {
        if (worker_.joinable()) worker_.join();
    });
}

void CatalogWatch::Run() {
    for (;;) {
        bool reconsult = false;
        std::uint64_t covering = 0;
        {
            std::unique_lock lock(signal_->mutex);
            signal_->cv.wait(lock, [this] { return signal_->stopping || signal_->changed; });
            if (signal_->stopping) return;
            signal_->changed = false;
            reconsult = std::exchange(signal_->reconsult, false);
            covering = signal_->raised;
        }
        // Nothing may leave the thread (std::terminate). A failed pass costs
        // this change its announcement; the next change runs a full one.
        try {
            Pass(reconsult);
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("model catalog: re-resolving after a change failed: {}",
                                         error.what());
        } catch (...) {
            common::DefaultLogger().warn("model catalog: re-resolving after a change failed");
        }
        {
            const std::lock_guard lock(signal_->mutex);
            signal_->settled = covering;
        }
        signal_->cv.notify_all();
    }
}

void CatalogWatch::Pass(bool reconsult) {
    // Its own changes raise the signal again: one more pass, which finds
    // the list as this one left it.
    // Asked between models: a stopping watch waits out one lookup at most.
    if (reconsult) {
        presets_.providers().ReconsultMetadata([signal = signal_] {
            const std::lock_guard lock(signal->mutex);
            return signal->stopping;
        });
    }
    std::string list = BuildModelList(presets_).SerializeAsString();
    if (list != last_list_) {
        last_list_ = std::move(list);
        const std::uint64_t generation =
            signal_->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        common::DefaultLogger().info("model catalog changed (generation {})", generation);
    }
    // Every pass, not only a changed list: a session's limits can change
    // where the list does not show it (an output cap, an effort rung's
    // parameters, the listing row a price is read from). Each compares on
    // its own and queues nothing when its model is answered as before.
    for (const auto& id : sessions_.LiveSessionIds()) {
        // One session's failure is its own: the others are still asked.
        try {
            if (const auto session = sessions_.Find(id)) session->RefreshModel();
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("session {}: taking the model's new limits failed: {}",
                                         id, error.what());
        } catch (...) {
            common::DefaultLogger().warn("session {}: taking the model's new limits failed", id);
        }
    }
}

}  // namespace minimal::rpc
