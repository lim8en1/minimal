#include "minimal/llm/metadata_catalog.hpp"

#include <exception>

#include "minimal/common/logger.hpp"

namespace minimal::llm {

bool MetadataCatalogRegistry::Register(std::string kind, std::shared_ptr<MetadataCatalog> catalog) {
    if (!catalog) return false;
    return AttributedRegistry::Register(std::move(kind), std::move(catalog));
}

bool MetadataCatalogRegistry::RegisterFallback(std::shared_ptr<MetadataCatalog> catalog) {
    if (!catalog) return false;
    for (const auto& existing : fallbacks_) {
        if (existing.get() == catalog.get()) return false;
    }
    fallbacks_.push_back(std::move(catalog));
    fallback_plugins_.push_back(attribution());
    return true;
}

void MetadataCatalogRegistry::ReportFailure(const MetadataCatalog& catalog, std::string owner,
                                            const std::string& what) const {
    // Once per catalog: a throw is the failure it wants reported, and a
    // listing of hundreds of models would otherwise say it hundreds of times.
    {
        const std::lock_guard<std::mutex> lock(reported_mutex_);
        if (!reported_.insert(&catalog).second) return;
        for (std::size_t i = 0; owner.empty() && i < fallbacks_.size(); ++i) {
            if (fallbacks_[i].get() == &catalog) owner = fallback_plugins_[i];
        }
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
            fallbacks_.erase(fallbacks_.begin() + static_cast<std::ptrdiff_t>(i));
            fallback_plugins_.erase(fallback_plugins_.begin() + static_cast<std::ptrdiff_t>(i));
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
    const std::lock_guard<std::mutex> lock(reported_mutex_);
    for (const auto& catalog : removed) {
        if (!still_held(catalog.get())) reported_.erase(catalog.get());
    }
}

MetadataResult MetadataCatalogRegistry::LookupForQuery(
    const MetadataQuery& query, MetadataMatch match) const {
    // The kind's own catalog first; its "no answer" leaves the question to
    // the fallbacks, a catalog that knows a few models of its kind must not
    // silence one that knows them all. Its throw is reported and counts as
    // UNAVAILABLE, not as a final miss: the fallbacks still get the question,
    // and a model nobody answered is asked again later instead of staying
    // unenriched until a restart.
    bool unavailable = false;
    MetadataCatalog* own = Find(query.backend);
    if (own != nullptr) {
        const std::string* owner = OwnerOf(query.backend);
        try {
            MetadataResult result = own->Lookup(query, match);
            if (result.answer) return result;
            unavailable = result.unavailable;
        } catch (const std::exception& error) {
            ReportFailure(*own, owner ? *owner : std::string{}, error.what());
            unavailable = true;
        } catch (...) {
            ReportFailure(*own, owner ? *owner : std::string{}, "a non-standard exception");
            unavailable = true;
        }
    }
    // First registered fallback that ANSWERS wins; a nullopt answer falls
    // through to the next. A throw is an unavailable answer here: a broken
    // enrichment catalog must not break resolution, which is the one promise
    // this seam makes.
    for (const auto& fallback : fallbacks_) {
        // One catalog in both places (a plugin's kind slot and its fallback)
        // is asked once: its answer above stands.
        if (fallback.get() == own) continue;
        try {
            MetadataResult result = fallback->Lookup(query, match);
            if (result.answer) return result;
            unavailable = unavailable || result.unavailable;
        } catch (const std::exception& error) {
            ReportFailure(*fallback, {}, error.what());
            unavailable = true;
        } catch (...) {
            ReportFailure(*fallback, {}, "a non-standard exception");
            unavailable = true;
        }
    }
    return MetadataResult{std::nullopt, unavailable};
}

}  // namespace minimal::llm
