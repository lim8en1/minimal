#include "minimal/plugins/plugin_loader.hpp"

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/config/provider_config_extensions.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>
#include <functional>
#include <iterator>
#include <optional>

#include "minimal/agent/compaction_strategy.hpp"
#include "minimal/agent/context_contributor.hpp"
#include "minimal/agent/mention_resolver.hpp"
#include "minimal/agent/preset_extensions.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/llm/model_catalog.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/llm/variant_params.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/plugins/policy.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_advisor.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/policy.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/tools/tool_source.hpp"

namespace minimal::plugins {

// Completes the type plugin_loader.hpp forward-declares. Not in the
// anonymous namespace below (unlike the RegisterXFn typedefs): it names a
// member type of PluginLoader itself, declared at minimal::plugins scope in
// the header.
struct ProjectCommandsPlugin {
    void* handle;
    std::string name;
    PluginRegistrationContext context;
};

namespace {

using AbiTagFn = const char* (*)();
using NameFn = const char* (*)();
using VersionFn = const char* (*)();
using RegisterToolsFn =
    void (*)(tools::ToolRegistry&, const PluginRegistrationContext&);
using RegisterProviderFactoriesFn =
    void (*)(llm::ProviderFactoryRegistry&, const PluginRegistrationContext&);
using RegisterSessionObserverFn =
    void (*)(agent::SessionObserverRegistry&, const PluginRegistrationContext&);
using RegisterCommandsFn =
    void (*)(commands::CommandRegistry&, const PluginRegistrationContext&);
using RegisterProjectCommandsFn = void (*)(commands::CommandRegistry&,
                                           const std::filesystem::path&,
                                           const PluginRegistrationContext&);
using ProjectCommandsFingerprintFn = void (*)(const std::filesystem::path&, std::string&);
using DescribeProjectContentFn = void (*)(const std::filesystem::path&,
                                          std::vector<config::ProjectContentCount>&);
using RegisterMentionResolverFn =
    void (*)(agent::MentionResolverRegistry&, const PluginRegistrationContext&);
using RegisterContextContributorsFn =
    void (*)(agent::ContextContributorRegistry&, const PluginRegistrationContext&);
using RegisterPermissionAdvisorFn =
    void (*)(tools::PermissionAdvisorRegistry&, const PluginRegistrationContext&);
using RegisterModelCatalogsFn =
    void (*)(llm::ModelCatalogRegistry&, const PluginRegistrationContext&);
using RegisterMetadataCatalogsFn =
    void (*)(llm::MetadataCatalogRegistry&, const PluginRegistrationContext&);
using RegisterVariantParamsFn =
    void (*)(llm::VariantParamsRegistry&, const PluginRegistrationContext&);
using RegisterTokenCountersFn =
    void (*)(llm::TokenCounterRegistry&, const PluginRegistrationContext&);
using RegisterCompactionStrategiesFn =
    void (*)(agent::CompactionStrategyRegistry&, const PluginRegistrationContext&);
using RegisterServicesFn =
    void (*)(ServiceRegistry&, const PluginRegistrationContext&);
using RegisterHookPointsFn =
    void (*)(hooks::HookDispatcher&, const PluginRegistrationContext&);

template <typename Fn>
Fn Lookup(void* handle, const char* symbol) {
    // Cast through void* rather than reinterpret_cast'ing the dlsym result
    // directly: converting object pointers to function pointers is conditionally
    // supported in C++, and this is the form POSIX documents.
    void* address = dlsym(handle, symbol);
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(address), "function/object pointer size mismatch");
    std::memcpy(&fn, &address, sizeof(fn));
    return fn;
}

PluginConfigSymbols ResolveConfigSymbols(void* handle) {
    PluginConfigSymbols symbols;
    symbols.schema = Lookup<decltype(symbols.schema)>(handle, "minimal_plugin_config_schema");
    symbols.validate =
        Lookup<decltype(symbols.validate)>(handle, "minimal_plugin_validate_config");
    symbols.reconfigure =
        Lookup<decltype(symbols.reconfigure)>(handle, "minimal_plugin_reconfigure");
    symbols.check = Lookup<decltype(symbols.check)>(handle, "minimal_plugin_check_config");
    return symbols;
}

// Runs a plugin's registration callback with the attribution window open,
// closing it and reporting on either exit. On a throw, `rollback` runs after
// the window closes: it strips what the plugin managed to register before
// failing (see LoadOne), because a user plugin's failure is only a warning and
// partially-initialized registrations would otherwise stay served.
//
// PLUGIN CODE IS NOT TRUSTED TO RETURN NORMALLY. These callbacks were called
// bare: a throw propagated out of LoadOne, out of LoadAll, into main() -- which
// has no handler -- so the process died with no diagnostic naming the plugin,
// and the attribution window stayed open, mis-attributing every registration
// after it to a plugin that had already failed. Every OTHER plugin entry point
// in this tree is wrapped (observers in Dispatch, commands in Dispatch, tools in
// ToolExecutor::Run); registration was the one that was not.
template <typename Open, typename Body, typename Close, typename Rollback>
bool GuardedRegistration(PluginRecord& record, const char* what, Open&& open, Body&& body,
                          Close&& close, Rollback&& rollback) {
    open();
    try {
        body();
    } catch (const std::exception& error) {
        close();
        rollback();
        record.status = LoadStatus::RegistrationThrew;
        record.error = std::string(what) + " threw: " + error.what();
        return false;
    } catch (...) {
        close();
        rollback();
        record.status = LoadStatus::RegistrationThrew;
        record.error = std::string(what) + " threw a non-standard exception";
        return false;
    }
    close();
    return true;
}

// Calls one of the required identity symbols (abi tag, name, version). They
// are plugin code like any hook: a throw is reported as this plugin's outcome
// -- `error` names the symbol -- instead of escaping LoadAll and skipping
// every candidate after it. Null when the call threw or returned null.
std::optional<std::string> CallIdentity(const char* (*fn)(), const char* symbol,
                                        std::string& error) {
    try {
        const char* value = fn();
        return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
    } catch (const std::exception& thrown) {
        error = std::string(symbol) + " threw: " + thrown.what();
    } catch (...) {
        error = std::string(symbol) + " threw a non-standard exception";
    }
    return std::nullopt;
}

// The data dir is keyed by the plugin's own declared name
// (minimal_plugin_name), which is plugin-controlled input: "../..", an
// absolute name, or anything carrying a separator would place the provisioned
// directory outside plugin_data_root (or replace it outright). A name is one
// plain directory component, nothing more. No other validation exists for
// record.name -- the name resolution checks collisions and dangling aliases,
// not name shape.
bool IsSafeDataDirName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string::npos &&
           name.find('\\') == std::string::npos;
}

}  // namespace

// One registry the loader drives: the ABI symbol that fills it, the label
// PluginRecord::registered files its entries under, and the uniform
// attribution/rollback surface every registry now offers.
struct PluginLoader::Target {
    Target(const char* symbol_in, const char* label_in) : symbol(symbol_in), label(label_in) {}
    virtual ~Target() = default;
    // Runs the plugin's hook if it exports one.
    virtual void Invoke(void* handle, const PluginRegistrationContext& context) = 0;
    virtual void Open(const std::string& plugin_name) = 0;
    virtual void Close() = 0;
    virtual void Remove(const std::string& plugin_name) = 0;
    // What `plugin_name` holds in this registry, for the startup listing.
    virtual std::vector<std::string> Owned(const std::string& plugin_name) const = 0;

    const char* symbol;
    const char* label;
};

namespace {

template <typename Registry>
class TargetFor final : public PluginLoader::Target {
public:
    using OwnedFn = std::function<std::vector<std::string>(const Registry&, const std::string&)>;

    TargetFor(const char* symbol, const char* label, Registry& registry, OwnedFn owned)
        : Target(symbol, label), registry_(registry), owned_(std::move(owned)) {}

    void Invoke(void* handle, const PluginRegistrationContext& context) override {
        using Fn = void (*)(Registry&, const PluginRegistrationContext&);
        if (auto fn = Lookup<Fn>(handle, symbol)) fn(registry_, context);
    }
    void Open(const std::string& plugin_name) override { registry_.SetAttribution(plugin_name); }
    void Close() override { registry_.ClearAttribution(); }
    void Remove(const std::string& plugin_name) override {
        registry_.RemoveByAttribution(plugin_name);
    }
    std::vector<std::string> Owned(const std::string& plugin_name) const override {
        return owned_(registry_, plugin_name);
    }

private:
    Registry& registry_;
    OwnedFn owned_;
};

template <typename Registry>
void AddTarget(std::vector<std::unique_ptr<PluginLoader::Target>>& targets, const char* symbol,
               const char* label, Registry* registry,
               typename TargetFor<Registry>::OwnedFn owned) {
    if (registry == nullptr) return;
    targets.push_back(
        std::make_unique<TargetFor<Registry>>(symbol, label, *registry, std::move(owned)));
}

// minimal_plugin_register_replaceable_commands: the plugin's own command set
// is opened only for a plugin exporting the hook, then handed to it. The
// command registry's attribution window does not apply (the set is the
// plugin's alone); a rollback closes the set (RemoveByAttribution).
class ReplaceableCommandsTarget final : public PluginLoader::Target {
public:
    explicit ReplaceableCommandsTarget(commands::CommandRegistry& registry)
        : Target("minimal_plugin_register_replaceable_commands", "command"),
          registry_(registry) {}

    void Invoke(void* handle, const PluginRegistrationContext& context) override {
        using Fn = void (*)(commands::ReplaceableCommands&, const PluginRegistrationContext&);
        if (auto fn = Lookup<Fn>(handle, symbol)) fn(registry_.OpenReplaceable(plugin_), context);
    }
    void Open(const std::string& plugin_name) override { plugin_ = plugin_name; }
    void Close() override { plugin_.clear(); }
    void Remove(const std::string& plugin_name) override {
        registry_.RemoveByAttribution(plugin_name);
    }
    // What the set holds now; it changes at each rescan.
    std::vector<std::string> Owned(const std::string& plugin_name) const override {
        std::vector<std::string> out;
        for (const auto& set : registry_.replaceable()) {
            if (set->plugin() != plugin_name) continue;
            for (const auto& entry : set->Current()->All()) out.push_back(entry.surface);
        }
        return out;
    }

private:
    commands::CommandRegistry& registry_;
    std::string plugin_;
};

// Owned() for registries keyed by kind.
template <typename Registry>
std::vector<std::string> KindsOwned(const Registry& registry, const std::string& plugin) {
    return registry.KeysOwnedBy(plugin);
}

// Owned() for registries whose entries carry no name of their own: one
// `description` per entry the plugin holds.
std::vector<std::string> Repeat(std::size_t count, const char* description) {
    return std::vector<std::string>(count, description);
}

}  // namespace

std::string_view ToString(LoadStatus status) {
    switch (status) {
        case LoadStatus::Loaded:                return "loaded";
        case LoadStatus::Disabled:              return "disabled";
        case LoadStatus::OpenFailed:            return "open failed";
        case LoadStatus::MissingRequiredSymbol: return "missing required symbol";
        case LoadStatus::AbiMismatch:           return "abi mismatch";
        case LoadStatus::RegistrationThrew:     return "registration threw";
        case LoadStatus::ConfigRefused:         return "config refused";
        case LoadStatus::DuplicateName:         return "duplicate name";
    }
    return "unknown";
}

std::vector<config::CheckResult> StartupConfigChecks(const std::vector<PluginRecord>& records,
                                                     const std::vector<PluginCandidate>& candidates,
                                                     const ServiceRegistry* services) {
    std::vector<config::CheckResult> out;
    const auto warn = [&out](const std::string& message) {
        out.push_back({config::CheckSeverity::Warning, "plugin_config", message});
    };
    for (const auto& record : records) {
        if (!record.ok() || record.config.check == nullptr) continue;
        const auto candidate =
            std::find_if(candidates.begin(), candidates.end(),
                         [&record](const PluginCandidate& c) { return c.file == record.file; });
        // The file the plugin registered with, minus core's member -- what the
        // check is handed on a save too.
        nlohmann::json config = candidate != candidates.end() && candidate->config.is_object()
                                    ? candidate->config
                                    : nlohmann::json::object();
        config.erase(kPluginPermissionsMember);
        const std::string label =
            common::PluginConfigLabel(common::kPluginConfigDirName, record.file.stem().string());
        ConfigCheckContext context;
        context.services = services;
        context.startup = true;
        context.budget = kStartupConfigCheckBudget;
        context.deadline = std::chrono::steady_clock::now() + kStartupConfigCheckBudget;
        context.cancelled = [deadline = context.deadline] {
            return std::chrono::steady_clock::now() >= deadline;
        };
        nlohmann::json rows = nlohmann::json::array();
        try {
            record.config.check(config, context, rows);
        } catch (const std::exception& error) {
            warn(label + ": the check failed: " + error.what());
            continue;
        } catch (...) {
            warn(label + ": the check failed");
            continue;
        }
        if (!rows.is_array()) continue;
        // A row is the plugin's: a wrongly typed field is skipped, never a
        // throw out of startup.
        const auto text = [](const nlohmann::json& row, const char* key) {
            const auto it = row.find(key);
            return it != row.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        for (const auto& row : rows) {
            if (!row.is_object()) continue;
            const std::string level = text(row, "level");
            if (level != "warning" && level != "error") continue;
            const std::string path = text(row, "path");
            warn(label + (path.empty() ? "" : " " + path) + ": " + text(row, "message"));
        }
    }
    return out;
}

PluginLoader::PluginLoader(HostRegistries registries, PluginStorage* storage,
                           std::filesystem::path plugin_data_root)
    : registries_(registries),
      storage_(storage),
      plugin_data_root_(std::move(plugin_data_root)) {
    BuildTargets();
}

void PluginLoader::BuildTargets() {
    AddTarget(targets_, "minimal_plugin_register_hook_points", "hook", registries_.hooks,
              [](const hooks::HookDispatcher& registry, const std::string& plugin) {
                  std::vector<std::string> out;
                  for (const auto& entry : registry.attributions()) {
                      if (entry.plugin_name == plugin) out.push_back(entry.point_name);
                  }
                  return out;
              });
    AddTarget(targets_, "minimal_plugin_register_tools", "tool", registries_.tools,
              [](const tools::ToolRegistry& registry, const std::string& plugin) {
                  std::vector<std::string> out;
                  for (const auto& entry : registry.attributions()) {
                      if (entry.plugin_name == plugin) out.push_back(entry.tool_name);
                  }
                  return out;
              });
    AddTarget(targets_, "minimal_plugin_register_provider_factories", "provider", registries_.providers,
              KindsOwned<llm::ProviderFactoryRegistry>);
    AddTarget(targets_, "minimal_plugin_register_commands", "command", registries_.commands,
              [](const commands::CommandRegistry& registry, const std::string& plugin) {
                  std::vector<std::string> out;
                  for (const auto& entry : registry.attributions()) {
                      if (entry.plugin_name == plugin) out.push_back(entry.surface_name);
                  }
                  return out;
              });
    if (registries_.commands != nullptr) {
        targets_.push_back(std::make_unique<ReplaceableCommandsTarget>(*registries_.commands));
    }
    AddTarget(targets_, "minimal_plugin_register_session_observer", "observer", registries_.observers,
              [](const agent::SessionObserverRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "session lifecycle");
              });
    AddTarget(targets_, "minimal_plugin_register_context_contributors", "context",
              registries_.context_contributors,
              [](const agent::ContextContributorRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "session prefill");
              });
    AddTarget(targets_, "minimal_plugin_register_turn_gates", "turn gate", registries_.turn_gates,
              [](const agent::TurnGateRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "prompt gate");
              });
    AddTarget(targets_, "minimal_plugin_register_stream_guards", "stream guard",
              registries_.stream_guards,
              [](const agent::StreamGuardRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "response guard");
              });
    AddTarget(targets_, "minimal_plugin_register_round_gates", "round gate",
              registries_.round_gates,
              [](const agent::RoundGateRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "request gate");
              });
    AddTarget(targets_, "minimal_plugin_register_round_guards", "round guard",
              registries_.round_guards,
              [](const agent::RoundGuardRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.CountOwnedBy(plugin), "tool round guard");
              });
    AddTarget(targets_, "minimal_plugin_register_reloadables", "reload", registries_.reloadables,
              [](const agent::ReloadRegistry& registry, const std::string& plugin) {
                  return registry.OwnedBy(plugin);
              });
    AddTarget(targets_, "minimal_plugin_register_mention_resolver", "mention", registries_.mention_resolvers,
              [](const agent::MentionResolverRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.OwnedBy(plugin) ? 1 : 0, "@-mention resolver");
              });
    AddTarget(targets_, "minimal_plugin_register_permission_advisor", "advisor",
              registries_.permission_advisors,
              [](const tools::PermissionAdvisorRegistry& registry, const std::string& plugin) {
                  return Repeat(registry.Has(plugin) ? 1 : 0, "permission prompts");
              });
    AddTarget(targets_, "minimal_plugin_register_permission_models", "permission model",
              registries_.permission_models, KindsOwned<tools::PermissionModelRegistry>);
    AddTarget(targets_, "minimal_plugin_register_tool_sources", "tool source",
              registries_.tool_sources, KindsOwned<tools::ToolSourceRegistry>);
    AddTarget(targets_, "minimal_plugin_register_model_catalogs", "catalog", registries_.model_catalogs,
              KindsOwned<llm::ModelCatalogRegistry>);
    AddTarget(targets_, "minimal_plugin_register_metadata_catalogs", "metadata",
              registries_.metadata_catalogs,
              [](const llm::MetadataCatalogRegistry& registry, const std::string& plugin) {
                  std::vector<std::string> out = registry.KeysOwnedBy(plugin);
                  if (registry.HasFallbackFrom(plugin)) out.push_back(kMetadataFallbackLabel);
                  return out;
              });
    AddTarget(targets_, "minimal_plugin_register_variant_params", "variant", registries_.variant_params,
              KindsOwned<llm::VariantParamsRegistry>);
    AddTarget(targets_, "minimal_plugin_register_token_counters", "token counter",
              registries_.token_counters, KindsOwned<llm::TokenCounterRegistry>);
    AddTarget(targets_, "minimal_plugin_register_compaction_strategies", "compaction",
              registries_.compaction_strategies, KindsOwned<agent::CompactionStrategyRegistry>);
    AddTarget(targets_, "minimal_plugin_register_provider_config_extensions", "providers.json",
              registries_.provider_config,
              [](const config::ProviderConfigExtensions& registry, const std::string& plugin) {
                  return registry.OwnedBy(plugin);
              });
    AddTarget(targets_, "minimal_plugin_register_preset_extensions", "preset",
              registries_.preset_extensions,
              [](const agent::PresetExtensionRegistry& registry, const std::string& plugin) {
                  return registry.OwnedBy(plugin);
              });
    AddTarget(targets_, "minimal_plugin_register_services", "service", registries_.services,
              [](const ServiceRegistry& registry, const std::string& plugin) {
                  std::vector<std::string> out;
                  for (const auto& entry : registry.attributions()) {
                      if (entry.plugin_name == plugin) out.push_back(entry.service_name);
                  }
                  return out;
              });
}

// Handles are intentionally leaked -- see LIFETIME in the header.
PluginLoader::~PluginLoader() = default;

void PluginLoader::ShutdownAll() {
    if (shut_down_) return;
    shut_down_ = true;
    // Contained like each plugin's shutdown below: a throw here (a join's
    // system_error, a log sink) must not keep every plugin from stopping,
    // and the flag above already turns away a second call.
    const auto contained = [](const char* what, const auto& step) {
        try {
            step();
        } catch (const std::exception& e) {
            common::DefaultLogger().warn("plugin shutdown: {} threw: {}", what, e.what());
        } catch (...) {
            common::DefaultLogger().warn("plugin shutdown: {} threw", what);
        }
    };
    if (registries_.observers != nullptr) {
        contained("the observers' shutdown", [this] { registries_.observers->Shutdown(); });
    }
    if (registries_.permission_advisors != nullptr) {
        contained("the advisor wait", [this] {
            if (!registries_.permission_advisors->WaitForAdvisorThreads(
                    tools::kAdvisorWindDownCeiling)) {
                common::DefaultLogger().warn(
                    "a permission advisor was still running at shutdown; the plugins stop "
                    "without it");
            }
        });
    }
    using ShutdownFn = void (*)();
    for (auto it = loaded_.rbegin(); it != loaded_.rend(); ++it) {
        auto fn = Lookup<ShutdownFn>(it->second, "minimal_plugin_shutdown");
        if (fn == nullptr) continue;
        try {
            fn();
        } catch (const std::exception& e) {
            common::DefaultLogger().warn("plugin '{}': shutdown threw: {}", it->first, e.what());
        } catch (...) {
            common::DefaultLogger().warn("plugin '{}': shutdown threw", it->first);
        }
    }
}

PluginRecord PluginLoader::LoadOne(const PluginCandidate& candidate) {
    PluginRecord record;
    record.file = candidate.file;
    record.provenance = candidate.provenance;

    if (!candidate.enabled) {
        record.status = LoadStatus::Disabled;
        return record;
    }

    // RTLD_NOW so an unresolved symbol surfaces here, with a name attached,
    // rather than as a crash the first time that code path runs.
    // RTLD_LOCAL keeps this plugin's symbols out of the global namespace; it does
    // not prevent resolving *host* symbols, which is what plugins actually need.
    void* handle = dlopen(candidate.file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        record.status = LoadStatus::OpenFailed;
        const char* message = dlerror();
        record.error = message ? message : "dlopen failed";
        return record;
    }
    handles_.push_back(handle);

    auto abi_tag_fn = Lookup<AbiTagFn>(handle, "minimal_plugin_abi_tag");
    auto name_fn = Lookup<NameFn>(handle, "minimal_plugin_name");
    auto version_fn = Lookup<VersionFn>(handle, "minimal_plugin_version");
    if (abi_tag_fn == nullptr || name_fn == nullptr || version_fn == nullptr) {
        record.status = LoadStatus::MissingRequiredSymbol;
        record.error = "not a minimal plugin: missing minimal_plugin_abi_tag/name/version";
        return record;
    }

    // ABI tag is verified BEFORE any other exported plugin function is
    // called. Not before any plugin code at all: dlopen has already run the
    // module's static initializers -- which is why a disabled plugin is never
    // opened at startup. The old order
    // called name_fn()/version_fn() alongside the tag fetch -- both are
    // plugin-executed functions, and running them from a .so built against a
    // different toolchain/ABI is exactly what the ABI gate exists to prevent.
    // A mismatch report therefore names the FILE, not the plugin's own name
    // (which we no longer read).
    std::string threw;
    if (auto tag = CallIdentity(abi_tag_fn, "minimal_plugin_abi_tag", threw)) {
        record.abi_tag = std::move(*tag);
    }
    if (!threw.empty()) {
        record.status = LoadStatus::RegistrationThrew;
        record.error = std::move(threw);
        return record;
    }
    // Checked before any registration callback runs: a plugin built against a
    // different toolchain must never get to call into our types.
    if (record.abi_tag != std::string(common::AbiTag())) {
        record.status = LoadStatus::AbiMismatch;
        record.error = "built for '" + record.abi_tag + "', host is '" +
                        std::string(common::AbiTag()) + "' -- rebuild the plugin";
        return record;
    }

    // Safe now: the ABI matched, so these run against compatible types.
    // One at a time: a plugin whose name threw has already failed, so its
    // version code does not run (and cannot overwrite the first error).
    if (auto name = CallIdentity(name_fn, "minimal_plugin_name", threw)) {
        record.name = std::move(*name);
    }
    if (threw.empty()) {
        if (auto version = CallIdentity(version_fn, "minimal_plugin_version", threw)) {
            record.version = std::move(*version);
        }
    }
    if (!threw.empty()) {
        record.status = LoadStatus::RegistrationThrew;
        record.error = std::move(threw);
        return record;
    }
    record.config = ResolveConfigSymbols(handle);

    // An empty name is the sentinel core registrations attribute themselves
    // to: if this plugin registered something and a later hook threw,
    // rollback's Remove("") would strip core's entries. A duplicate name would
    // make a rollback of the second copy strip the first's registrations. Both
    // are rejected before any registration hook runs.
    if (record.name.empty()) {
        record.status = LoadStatus::MissingRequiredSymbol;
        record.error = "minimal_plugin_name() returned null or an empty string";
        return record;
    }
    for (const auto& [loaded_name, loaded_handle] : loaded_) {
        if (loaded_name == record.name) {
            record.status = LoadStatus::DuplicateName;
            record.error = "a plugin named '" + record.name +
                           "' is already loaded -- disable one of the two copies";
            return record;
        }
    }

    // A plugins.d file that exists but cannot be read fails the plugin the
    // same way its own parser refusing a value does: running it with {}
    // would silently drop every setting the user wrote.
    if (candidate.config_error) {
        record.status = LoadStatus::ConfigRefused;
        record.error = *candidate.config_error;
        return record;
    }
    // A plugin that parses its own file refuses an unknown key itself; one
    // that declares no settings never reads the file, so a typo in it would
    // be silently ignored. Refused here, with the same outcome.
    if (!record.config.DeclaresSettings()) {
        const std::string error = CheckSettingsFreeConfig(
            candidate.config,
            common::PluginConfigLabel(common::kPluginConfigDirName, candidate.file.stem().string()));
        if (!error.empty()) {
            record.status = LoadStatus::ConfigRefused;
            record.error = error;
            return record;
        }
    }

    // Everything the registration hooks see: THIS plugin's own plugins.d
    // file, the services, storage and data dir. Built once per plugin, before
    // any hook runs.
    PluginRegistrationContext context;
    // Always an object: "no config" is {}, never null, so every plugin parser
    // sees one shape. The `permissions` member is core's -- the operator's
    // permission slice for this plugin's tools (permission_spec.hpp) -- so it
    // is lifted out before the plugin's own parser could refuse it.
    context.config = candidate.config.is_object() ? candidate.config : nlohmann::json::object();
    if (auto it = context.config.find(kPluginPermissionsMember); it != context.config.end()) {
        operator_permission_slices_[record.name] = *it;
        context.config.erase(it);
    }
    // The consumer side of the service channel: the same registry that
    // register_services below dispatches into, so a plugin capturing this
    // pointer at registration resolves services from this process's registry.
    context.services = registries_.services;
    // Per-plugin storage and its own data dir. The dir is provisioned HERE,
    // keyed by the plugin's declared name, because only the host can guarantee
    // it exists before the hooks that will use it run.
    context.storage = storage_;
    context.report_warning = [this, name = record.name](const std::string& message) {
        warnings_[name].push_back(message);
    };
    if (!plugin_data_root_.empty() && !record.name.empty()) {
        if (!IsSafeDataDirName(record.name)) {
            // Skip provisioning, keep loading: the plugin simply runs with
            // context.data_dir unset rather than writing outside the root.
            common::DefaultLogger().warn(
                "plugin '{}': refusing to provision a data dir for an unsafe name",
                record.name);
        } else {
            std::error_code ec;
            const auto dir = plugin_data_root_ / record.name;
            std::filesystem::create_directories(dir, ec);
            if (ec) {
                common::DefaultLogger().warn("plugin '{}': could not create data dir {}: {}",
                                             record.name, dir.string(), ec.message());
            } else {
                context.data_dir = dir;
            }
        }
    }

    // A user plugin's failure is only a warning, so a plugin whose hook throws
    // must not leave live, attributed registrations behind: everything it
    // registered, in every registry, is removed.
    // The loader's own per-plugin state goes too: a failed plugin's
    // permission slice would warn as governing no tool and be inherited by a
    // later plugin of the same name (failed plugins never enter loaded_, so
    // the duplicate check lets one through). Its warnings stay on its record.
    auto rollback = [this, &record] {
        for (const auto& target : targets_) target->Remove(record.name);
        operator_permission_slices_.erase(record.name);
        if (const auto it = warnings_.find(record.name); it != warnings_.end()) {
            record.warnings = std::move(it->second);
            warnings_.erase(it);
        }
        common::DefaultLogger().warn(
            "plugin '{}': registration threw; everything it registered was removed", record.name);
    };

    // Each hook runs inside its registry's attribution window, which is what
    // lets a collision name both plugins and a rollback find what to remove.
    // Order matters once: hook points go first, so a tool can capture the
    // HookPoint handle its own plugin just registered.
    for (const auto& target : targets_) {
        if (!GuardedRegistration(
                record, target->symbol, [&] { target->Open(record.name); },
                [&] { target->Invoke(handle, context); }, [&] { target->Close(); }, rollback)) {
            return record;
        }
    }
    for (const auto& target : targets_) {
        std::vector<std::string> owned = target->Owned(record.name);
        if (owned.empty()) continue;
        // Appended: two targets share "command" (a plugin's code commands
        // and its replaceable set).
        auto& listed = record.registered[target->label];
        listed.insert(listed.end(), owned.begin(), owned.end());
    }
    // Moved out, as rollback does: nothing reads warnings_ after this load.
    if (const auto it = warnings_.find(record.name); it != warnings_.end()) {
        record.warnings = std::move(it->second);
        warnings_.erase(it);
    }

    // The OPTIONAL per-root commands hook is never CALLED here (there is no
    // project root at startup) -- only remembered, with a copy of this
    // plugin's `context`, for RegisterProjectCommands to call later, per root.
    if (registries_.commands != nullptr &&
        Lookup<RegisterProjectCommandsFn>(handle, "minimal_plugin_register_project_commands") !=
            nullptr) {
        auto plugin = std::make_unique<ProjectCommandsPlugin>(
            ProjectCommandsPlugin{handle, record.name, context});
        // The hook runs long after this load, when nothing reads warnings_
        // any more: a warning there is logged (plugin_context.hpp), not
        // stored where it would only grow with every rebuild.
        plugin->context.report_warning = [name = record.name](const std::string& message) {
            common::DefaultLogger().warn("plugin '{}': {}", name, message);
        };
        project_command_plugins_.push_back(std::move(plugin));
    }

    // Loaded only after the LAST hook completed: the sanity check skips
    // Loaded records, so a failure must never be reported as one.
    record.status = LoadStatus::Loaded;
    loaded_.emplace_back(record.name, handle);

    return record;
}

std::vector<PluginRecord> PluginLoader::LoadAll(const std::vector<PluginCandidate>& candidates) {
    std::vector<PluginRecord> records;
    records.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        records.push_back(LoadOne(candidate));
    }
    return records;
}

void PluginLoader::RegisterProjectCommands(commands::CommandRegistry& registry,
                                           const std::filesystem::path& project_root) const {
    for (const auto& plugin_ptr : project_command_plugins_) {
        const ProjectCommandsPlugin& plugin = *plugin_ptr;
        auto fn = Lookup<RegisterProjectCommandsFn>(plugin.handle,
                                                     "minimal_plugin_register_project_commands");
        if (fn == nullptr) continue;   // checked at LoadOne time; defensive
        // Same attribution window register_commands uses, for the same
        // reason: a collision within this project registry should be able to
        // name which plugin is responsible.
        registry.SetAttribution(plugin.name);
        bool threw = true;
        try {
            fn(registry, project_root, plugin.context);
            threw = false;
        } catch (const std::exception& error) {
            common::DefaultLogger().warn(
                "plugin '{}': minimal_plugin_register_project_commands threw for project root "
                "'{}': {}; its commands for that root were removed",
                plugin.name, project_root.string(), error.what());
        } catch (...) {
            common::DefaultLogger().warn(
                "plugin '{}': minimal_plugin_register_project_commands threw a non-standard "
                "exception for project root '{}'; its commands for that root were removed",
                plugin.name, project_root.string());
        }
        registry.ClearAttribution();
        // The caller caches this registry until the fingerprint changes, and
        // the other plugins' commands in it are good: strip only this
        // plugin's half-finished share, the same rollback startup applies.
        if (threw) registry.RemoveByAttribution(plugin.name);
    }
}

std::string PluginLoader::ProjectCommandsFingerprint(
    const std::filesystem::path& project_root) const {
    std::string out;
    for (const auto& plugin_ptr : project_command_plugins_) {
        const ProjectCommandsPlugin& plugin = *plugin_ptr;
        auto fn = Lookup<ProjectCommandsFingerprintFn>(
            plugin.handle, "minimal_plugin_project_commands_fingerprint");
        if (fn == nullptr) continue;
        // The ABI says "must not throw"; a plugin that does anyway costs a
        // rebuild on every lookup (its value reads as changed), never a
        // failed lookup.
        std::string value;
        try {
            fn(project_root, value);
        } catch (...) {
            value = "<threw>";
        }
        out += plugin.name;
        out += '\0';
        out += value;
        out += '\0';
    }
    return out;
}

void PluginLoader::DescribeProjectContent(const std::filesystem::path& project_root,
                                          std::vector<config::ProjectContentCount>& out) const {
    for (const auto& [name, handle] : loaded_) {
        auto fn = Lookup<DescribeProjectContentFn>(handle, "minimal_plugin_describe_project_content");
        if (fn == nullptr) continue;
        std::vector<config::ProjectContentCount> found;
        try {
            fn(project_root, found);
        } catch (const std::exception& error) {
            common::DefaultLogger().warn(
                "plugin '{}': minimal_plugin_describe_project_content threw for '{}': {}", name,
                project_root.string(), error.what());
            continue;
        } catch (...) {
            common::DefaultLogger().warn(
                "plugin '{}': minimal_plugin_describe_project_content threw for '{}'", name,
                project_root.string());
            continue;
        }
        out.insert(out.end(), found.begin(), found.end());
    }
}

std::string CheckSettingsFreeConfig(const nlohmann::json& config, const std::string& label) {
    if (!config.is_object()) return {};  // discovery already refused a non-object file
    try {
        config::Reader reader(config, label);
        for (const auto& [key, unused] : config.items()) {
            (void)unused;
            if (config::IsCommentKey(key) || key == kPluginPermissionsMember) continue;
            reader.Fail(key, std::string("unknown field -- this plugin takes no settings (known: ") +
                                 kPluginPermissionsMember + ")");
        }
    } catch (const config::ConfigError& error) {
        return error.what();
    }
    return {};
}

InspectedPlugin InspectPluginConfig(const std::filesystem::path& file) {
    InspectedPlugin out;
    // The same open and ABI gate as LoadOne, and nothing after them: no
    // registration hook, no context, no storage.
    void* handle = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* message = dlerror();
        out.error = message ? message : "dlopen failed";
        return out;
    }
    auto abi_tag_fn = Lookup<AbiTagFn>(handle, "minimal_plugin_abi_tag");
    auto name_fn = Lookup<NameFn>(handle, "minimal_plugin_name");
    if (abi_tag_fn == nullptr || name_fn == nullptr) {
        out.error = "not a minimal plugin: missing minimal_plugin_abi_tag/name";
        return out;
    }
    std::string threw;
    const auto tag = CallIdentity(abi_tag_fn, "minimal_plugin_abi_tag", threw);
    if (!threw.empty()) {
        out.error = std::move(threw);
        return out;
    }
    if (!tag || *tag != common::AbiTag()) {
        out.error = "built for '" + tag.value_or("") + "', host is '" +
                    std::string(common::AbiTag()) + "' -- rebuild the plugin";
        return out;
    }
    if (auto name = CallIdentity(name_fn, "minimal_plugin_name", threw)) out.name = *name;
    if (!threw.empty()) {
        out.error = std::move(threw);
        return out;
    }
    out.config = ResolveConfigSymbols(handle);
    return out;
}

}  // namespace minimal::plugins
