// metadata-modelsdev -- models.dev (https://models.dev) as a metadata catalog
// (minimal/llm/metadata_catalog.hpp): fills a model's missing context window,
// output cap and effort ladder for any backend kind, after the entry's config
// and its backend's own listing. Lazy: nothing is fetched until the first
// lookup.

#include <memory>

#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"

#include "modelsdev_catalog.hpp"
#include "modelsdev_settings.hpp"

namespace {

// Held for minimal_plugin_shutdown: the refresh thread is joined there, so
// nothing writes the stored copy once the host is shutting down.
std::shared_ptr<minimal::metadata_modelsdev::ModelsDevCatalog>& Catalog() {
    static std::shared_ptr<minimal::metadata_modelsdev::ModelsDevCatalog> catalog;
    return catalog;
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName,
                                       minimal::metadata_modelsdev::kPluginName),
    [](const nlohmann::json& config) {
        (void)minimal::metadata_modelsdev::ParseSettings(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("metadata-modelsdev")

void minimal_plugin_register_metadata_catalogs(
    minimal::llm::MetadataCatalogRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    using namespace minimal::metadata_modelsdev;
    const Settings settings = ParseSettings(context.config);
    // core.pending_tasks holds the server up while a background refresh runs.
    auto* tasks = context.services != nullptr
                      ? static_cast<minimal::lifetime::PendingTaskService*>(
                            context.services->Find(minimal::lifetime::kPendingTaskServiceName))
                      : nullptr;
    // The stored copy is a file in the plugin's own data dir (none: memory
    // only, downloaded once per server run).
    std::filesystem::path store_file;
    if (!context.data_dir.empty()) store_file = context.data_dir / kStoreFileName;
    Catalog() = std::make_shared<ModelsDevCatalog>(
        settings, std::move(store_file), HttpFetcher(settings.fetch_timeout), SystemNow, tasks);
    // A fallback, not a kind slot: models.dev knows models of every wire
    // shape, and a kind slot would displace another plugin's own catalog.
    registry.RegisterFallback(Catalog());
}

void minimal_plugin_shutdown() {
    if (Catalog()) Catalog()->Shutdown();
}

}  // extern "C"
