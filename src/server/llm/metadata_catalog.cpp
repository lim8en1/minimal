#include "minimal/llm/metadata_catalog.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/common/logger.hpp"

namespace minimal::llm {

bool MetadataCatalogRegistry::Register(std::string kind, std::shared_ptr<MetadataCatalog> catalog) {
    if (!catalog) return false;
    return AttributedRegistry::Register(std::move(kind), std::move(catalog));
}

namespace {

constexpr const char* kNoThinkingRung = "none";

bool HasLadder(const MetadataAnswer& answer) {
    return !answer.efforts.empty() || answer.thinking_toggle;
}

// `from`'s fields where `into` has none. The ladder moves whole: one
// catalog's efforts with another's toggle would be a ladder neither said.
void FillGaps(MetadataAnswer& into, MetadataAnswer&& from) {
    if (!into.context_window_tokens) into.context_window_tokens = from.context_window_tokens;
    if (!into.max_tokens) into.max_tokens = from.max_tokens;
    if (!HasLadder(into)) {
        into.efforts = std::move(from.efforts);
        into.thinking_toggle = from.thinking_toggle;
    }
}

bool Complete(const MetadataAnswer& answer) {
    return answer.context_window_tokens && answer.max_tokens && HasLadder(answer);
}

}  // namespace

std::vector<std::string> MetadataEffortLadder(const MetadataAnswer& answer) {
    std::vector<std::string> ladder;
    if (answer.thinking_toggle &&
        std::find(answer.efforts.begin(), answer.efforts.end(), kNoThinkingRung) ==
            answer.efforts.end()) {
        ladder.emplace_back(kNoThinkingRung);
    }
    ladder.insert(ladder.end(), answer.efforts.begin(), answer.efforts.end());
    return ladder;
}

bool MetadataCatalogRegistry::RegisterFallback(std::shared_ptr<MetadataCatalog> catalog,
                                               int priority) {
    if (!catalog) return false;
    for (const auto& existing : fallbacks_) {
        if (existing.get() == catalog.get()) return false;
    }
    // After every fallback of a lower or equal priority: equal ones keep
    // registration order.
    const auto at = static_cast<std::ptrdiff_t>(
        std::upper_bound(fallback_priorities_.begin(), fallback_priorities_.end(), priority) -
        fallback_priorities_.begin());
    fallbacks_.insert(fallbacks_.begin() + at, std::move(catalog));
    fallback_plugins_.insert(fallback_plugins_.begin() + at, attribution());
    fallback_priorities_.insert(fallback_priorities_.begin() + at, priority);
    return true;
}

void MetadataCatalogRegistry::ReportFailure(const MetadataCatalog& catalog,
                                            const std::string& owner,
                                            const std::string& what) const {
    // Once per catalog: a throw is the failure it wants reported, and a
    // listing of hundreds of models would otherwise say it hundreds of times.
    {
        const std::lock_guard<std::mutex> lock(reported_mutex_);
        if (!reported_.insert(&catalog).second) return;
    }
    common::DefaultLogger().warn(
        "metadata catalog{}{} failed ({}); its models get no metadata from it",
        owner.empty() ? "" : " of plugin '", owner.empty() ? "" : owner + "'", what);
}

MetadataCatalog* MetadataCatalogRegistry::Find(std::string_view kind) const {
    const auto* entry = FindEntry(kind);
    return entry == nullptr ? nullptr : entry->get();
}

bool MetadataCatalogRegistry::HasFallbackFrom(const std::string& plugin_name) const {
    for (const auto& plugin : fallback_plugins_) {
        if (plugin == plugin_name) return true;
    }
    return false;
}

void MetadataCatalogRegistry::RemoveByAttribution(const std::string& plugin_name) {
    // The removed plugin's catalogs, kept alive until their "already
    // reported" is settled below.
    std::vector<std::shared_ptr<MetadataCatalog>> removed;
    for (const auto& kind : KeysOwnedBy(plugin_name)) {
        if (const auto* entry = FindEntry(kind)) removed.push_back(*entry);
    }
    for (std::size_t i = 0; i < fallbacks_.size(); ++i) {
        if (fallback_plugins_[i] == plugin_name) removed.push_back(fallbacks_[i]);
    }
    AttributedRegistry::RemoveByAttribution(plugin_name);
    for (std::size_t i = fallbacks_.size(); i-- > 0;) {
        if (fallback_plugins_[i] == plugin_name) {
            const auto at = static_cast<std::ptrdiff_t>(i);
            fallbacks_.erase(fallbacks_.begin() + at);
            fallback_plugins_.erase(fallback_plugins_.begin() + at);
            fallback_priorities_.erase(fallback_priorities_.begin() + at);
        }
    }
    // A removed catalog's address may be a later one's: its "already
    // reported" must not silence that one's first failure. Only once it is
    // unregistered, and only when no surviving registration -- another
    // plugin's kind slot or fallback -- still holds the same catalog, whose
    // failure was reported and must stay reported once.
    const auto still_held = [this](const MetadataCatalog* catalog) {
        for (const auto& kind : kinds()) {
            if (const auto* entry = FindEntry(kind); entry != nullptr && entry->get() == catalog) {
                return true;
            }
        }
        for (const auto& fallback : fallbacks_) {
            if (fallback.get() == catalog) return true;
        }
        return false;
    };
    // Settled before the lock: it guards reported_ alone.
    std::erase_if(removed, [&still_held](const std::shared_ptr<MetadataCatalog>& catalog) {
        return still_held(catalog.get());
    });
    const std::lock_guard<std::mutex> lock(reported_mutex_);
    for (const auto& catalog : removed) reported_.erase(catalog.get());
}

MetadataResult MetadataCatalogRegistry::LookupForQuery(
    const MetadataQuery& query, MetadataMatch match) const {
    std::optional<MetadataAnswer> merged;
    bool unavailable = false;
    const auto absorb = [&](MetadataResult result) {
        unavailable = unavailable || result.unavailable;
        if (!result.answer) return;
        if (!merged) {
            merged = std::move(result.answer);
        } else {
            FillGaps(*merged, std::move(*result.answer));
        }
    };
    // The kind's own catalog first; what it leaves open is the fallbacks'
    // to fill: a catalog that knows a few models of its kind must not
    // silence one that knows them all. Its throw is reported and counts as
    // UNAVAILABLE, not as a final miss: the fallbacks still get the question,
    // and a model nobody answered is asked again later instead of staying
    // unenriched until a restart.
    MetadataCatalog* own = Find(query.backend);
    if (own != nullptr) {
        const std::string* owner = OwnerOf(query.backend);
        try {
            absorb(own->Lookup(query, match));
        } catch (const std::exception& error) {
            ReportFailure(*own, owner ? *owner : std::string{}, error.what());
            unavailable = true;
        } catch (...) {
            ReportFailure(*own, owner ? *owner : std::string{}, "a non-standard exception");
            unavailable = true;
        }
    }
    // A throw is an unavailable answer here: a broken enrichment catalog
    // must not break resolution, which is the one promise this seam makes.
    for (std::size_t i = 0; i < fallbacks_.size(); ++i) {
        if (merged && Complete(*merged)) break;
        const auto& fallback = fallbacks_[i];
        // One catalog in both places (a plugin's kind slot and its fallback)
        // is asked once: its answer above stands.
        if (fallback.get() == own) continue;
        try {
            absorb(fallback->Lookup(query, match));
        } catch (const std::exception& error) {
            ReportFailure(*fallback, fallback_plugins_[i], error.what());
            unavailable = true;
        } catch (...) {
            ReportFailure(*fallback, fallback_plugins_[i], "a non-standard exception");
            unavailable = true;
        }
    }
    return MetadataResult{std::move(merged), unavailable};
}

}  // namespace minimal::llm
