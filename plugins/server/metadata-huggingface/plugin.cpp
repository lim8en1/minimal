// metadata-huggingface -- Hugging Face as a metadata catalog
// (minimal/llm/metadata_catalog.hpp): a self-hosted model's effort ladder
// and thinking toggle, read from its upstream repository's chat template,
// for models whose listing names their weights and that no earlier source
// gave a ladder. Lazy: nothing is fetched until the first lookup.

#include <memory>

#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "hf_catalog.hpp"
#include "hf_settings.hpp"

namespace {

// Held for minimal_plugin_shutdown: the request in flight is abandoned and
// waited out there, so nothing writes the stored answers once the host is
// shutting down.
std::shared_ptr<minimal::metadata_huggingface::HuggingFaceCatalog>& Catalog() {
    static std::shared_ptr<minimal::metadata_huggingface::HuggingFaceCatalog> catalog;
    return catalog;
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName,
                                       minimal::metadata_huggingface::kPluginName),
    [](const nlohmann::json& config) {
        (void)minimal::metadata_huggingface::ParseSettings(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("metadata-huggingface")

void minimal_plugin_register_metadata_catalogs(
    minimal::llm::MetadataCatalogRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    using namespace minimal::metadata_huggingface;
    const Settings settings = ParseSettings(context.config);
    // core.pending_tasks: a lookup on the network is a task the exit cancels.
    auto* tasks = context.services != nullptr
                      ? static_cast<minimal::lifetime::PendingTaskService*>(
                            context.services->Find(minimal::lifetime::kPendingTaskServiceName))
                      : nullptr;
    // The answers are a file in the plugin's own data dir (none: memory
    // only, looked up again each server run).
    std::filesystem::path store_file;
    if (!context.data_dir.empty()) store_file = context.data_dir / kStoreFileName;
    Catalog() = std::make_shared<HuggingFaceCatalog>(settings, std::move(store_file),
                                                     HttpFetcher(settings.fetch_timeout),
                                                     SystemNow, tasks);
    // A fallback ranked after the others: it answers for any backend whose
    // listing names a model's weights, and only what they leave open.
    registry.RegisterFallback(Catalog(), kFallbackPriority);
}

void minimal_plugin_shutdown() {
    if (Catalog()) Catalog()->Shutdown();
}

}  // extern "C"
