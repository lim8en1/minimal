#pragma once

// Every core config file the server reads at startup, loaded once. Loading
// only parses; it never judges cross-file consistency -- that is the startup
// sanity check's job, against the loaded bundle. A file that fails to load
// leaves its member default-constructed and a Fatal problem naming it;
// settings and providers also clear their `*_loaded` flag (the checks that
// read them skip on it -- nothing reads a failed hooks.json).

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "minimal/config/hooks_config.hpp"
#include "minimal/config/providers_config.hpp"
#include "minimal/config/settings_config.hpp"

namespace minimal::config {

enum class CheckSeverity { Fatal, Warning };

// One startup diagnostic. Fatal aborts startup; Warning degrades and goes on.
struct CheckResult {
    CheckSeverity severity;
    std::string check_name;  // stable identifier, e.g. "usable_provider"
    std::string message;     // human-readable; names the offending file/entry/plugin
};

struct ConfigBundle {
    SettingsConfig settings;
    bool settings_loaded = false;
    ProvidersConfig providers;
    bool providers_loaded = false;
    HooksConfig hooks;
    // What went wrong loading, in file order. settings/providers/
    // hooks failures are Fatal (serving depends on them, or -- hooks -- a
    // silently dropped guard would be the dangerous outcome). plugins.json is
    // not part of the bundle: main reads it before plugin load and reports
    // its problems as Fatal config_parse beside these. (mcps.json and
    // channels.json belong to the MCP plugin, which loads and validates them
    // itself.)
    std::vector<CheckResult> problems;
    // How many of `problems` are LoadSettingsBundle's: a re-completion keeps
    // those and drops the rest, as it drops the rest's providers and hooks.
    std::size_t settings_problems = 0;
};

// settings.json alone: the server needs it before plugin load (logging,
// project trust), stages before the rest of the bundle can load (providers
// need the plugins' variant hooks and translators). The bundle it returns is
// what LoadRestOfConfigBundle completes, so the file is parsed once.
ConfigBundle LoadSettingsBundle(const std::filesystem::path& config_dir);

// Loads every file under `config_dir` that LoadSettingsBundle did not.
// Never throws for a file's content. `variant_params` resolves a
// providers.json list-form variant recipe at parse time (see
// VariantParametersFor). `provider_extensions` (nullable): plugin
// translators and credential sources for providers.json.
void LoadRestOfConfigBundle(ConfigBundle& bundle, const std::filesystem::path& config_dir,
                            const VariantParamsHook& variant_params,
                            const ProviderConfigExtensions* provider_extensions = nullptr);

// Both of the above, for a caller with nothing to do between them.
ConfigBundle LoadConfigBundle(const std::filesystem::path& config_dir,
                              const VariantParamsHook& variant_params,
                              const ProviderConfigExtensions* provider_extensions = nullptr);

}  // namespace minimal::config
