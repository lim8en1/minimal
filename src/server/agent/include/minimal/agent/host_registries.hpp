#pragma once

// Every process-wide registry plugins fill and core reads, in one place.
//
// main() builds the registries once and hands this struct -- by value; it is
// just pointers -- to each consumer's constructor (the plugin loader, the
// session registry, the RPC service), instead of threading each registry
// through its own constructor argument or post-construction setter. A null
// pointer means "this host does not offer that seam" (tests leave most of
// them null); consumers treat it exactly as they treated a null argument.
//
// The registries outlive every consumer (process lifetime, see main.cpp).

namespace minimal::tools {
class ToolRegistry;
class PermissionAdvisorRegistry;
class PermissionModelRegistry;
class ToolSourceRegistry;
}  // namespace minimal::tools
namespace minimal::llm {
class ProviderFactoryRegistry;
class ModelCatalogRegistry;
class MetadataCatalogRegistry;
class VariantParamsRegistry;
class TokenCounterRegistry;
}  // namespace minimal::llm
namespace minimal::commands {
class CommandRegistry;
}  // namespace minimal::commands
namespace minimal::agent {
class SessionObserverRegistry;
class CompactionStrategyRegistry;
class ContextContributorRegistry;
class MentionResolverRegistry;
class PresetExtensionRegistry;
class TurnGateRegistry;
class StreamGuardRegistry;
class RoundGateRegistry;
class RoundGuardRegistry;
class ReloadRegistry;
}  // namespace minimal::agent
namespace minimal::hooks {
class HookDispatcher;
}  // namespace minimal::hooks
namespace minimal::config {
class ProviderConfigExtensions;
}  // namespace minimal::config

namespace minimal::plugins {

class ServiceRegistry;

struct HostRegistries {
    tools::ToolRegistry* tools = nullptr;
    llm::ProviderFactoryRegistry* providers = nullptr;
    commands::CommandRegistry* commands = nullptr;
    agent::SessionObserverRegistry* observers = nullptr;
    tools::PermissionAdvisorRegistry* permission_advisors = nullptr;
    tools::PermissionModelRegistry* permission_models = nullptr;
    tools::ToolSourceRegistry* tool_sources = nullptr;
    llm::ModelCatalogRegistry* model_catalogs = nullptr;
    llm::MetadataCatalogRegistry* metadata_catalogs = nullptr;
    llm::VariantParamsRegistry* variant_params = nullptr;
    // Input-token counters by name (token_counter.hpp).
    llm::TokenCounterRegistry* token_counters = nullptr;
    agent::CompactionStrategyRegistry* compaction_strategies = nullptr;
    agent::ContextContributorRegistry* context_contributors = nullptr;
    agent::MentionResolverRegistry* mention_resolvers = nullptr;
    ServiceRegistry* services = nullptr;
    // The hook mechanism: plugins register points here; sessions emit through it.
    hooks::HookDispatcher* hooks = nullptr;
    // providers.json translators and credential sources (read once, at config load).
    config::ProviderConfigExtensions* provider_config = nullptr;
    // Per-preset tool definitions and system-prompt appendices (resolve time).
    agent::PresetExtensionRegistry* preset_extensions = nullptr;
    // Prompt vetoes consulted at turn start (turn_gate.hpp).
    agent::TurnGateRegistry* turn_gates = nullptr;
    // Watchers that may cut a streaming response off (stream_guard.hpp).
    agent::StreamGuardRegistry* stream_guards = nullptr;
    // Vetoes on each provider request (round_gate.hpp).
    agent::RoundGateRegistry* round_gates = nullptr;
    // Watchers that may stop a turn between tool rounds (round_guard.hpp).
    agent::RoundGuardRegistry* round_guards = nullptr;
    // Caches of prompt content refreshed at session start and by /reload
    // (reload_registry.hpp).
    agent::ReloadRegistry* reloadables = nullptr;
};

}  // namespace minimal::plugins
