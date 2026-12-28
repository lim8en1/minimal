#include "minimal/llm/metadata_catalog.hpp"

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
    AttributedRegistry::RemoveByAttribution(plugin_name);
    for (std::size_t i = fallbacks_.size(); i-- > 0;) {
        if (fallback_plugins_[i] == plugin_name) {
            fallbacks_.erase(fallbacks_.begin() + static_cast<std::ptrdiff_t>(i));
            fallback_plugins_.erase(fallback_plugins_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}

MetadataResult MetadataCatalogRegistry::LookupForQuery(
    const MetadataQuery& query, MetadataMatch match) const {
    // The kind's own catalog first; its "no answer" leaves the question to
    // the fallbacks, a catalog that knows a few models of its kind must not
    // silence one that knows them all. Its throw propagates (the caller
    // reports it).
    bool unavailable = false;
    if (MetadataCatalog* own = Find(query.backend); own != nullptr) {
        MetadataResult result = own->Lookup(query, match);
        if (result.answer) return result;
        unavailable = result.unavailable;
    }
    // First registered fallback that ANSWERS wins; a nullopt answer falls
    // through to the next. A throw is "no answer" here: a broken enrichment
    // catalog must not break resolution, which is the one promise this seam
    // makes.
    for (const auto& fallback : fallbacks_) {
        try {
            MetadataResult result = fallback->Lookup(query, match);
            if (result.answer) return result;
            unavailable = unavailable || result.unavailable;
        } catch (...) {
        }
    }
    return MetadataResult{std::nullopt, unavailable};
}

}  // namespace minimal::llm
