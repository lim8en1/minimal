#include "minimal/config/config_bundle.hpp"

#include <cstddef>
#include <exception>
#include <string>

namespace minimal::config {
namespace {

CheckResult Fatal(const std::string& check, const std::string& message) {
    return {CheckSeverity::Fatal, check, message};
}

}  // namespace

ConfigBundle LoadSettingsBundle(const std::filesystem::path& dir) {
    ConfigBundle bundle;
    try {
        bundle.settings = LoadSettingsConfig(dir / "settings.json");
        bundle.settings_loaded = true;
    } catch (const std::exception& e) {
        // Serving requires this file: the preset registry and the session
        // service both consume it, so absence is fatal, not degraded.
        bundle.problems.push_back(Fatal("config_parse", e.what()));
    }
    bundle.settings_problems = bundle.problems.size();
    return bundle;
}

void LoadRestOfConfigBundle(ConfigBundle& bundle, const std::filesystem::path& dir,
                            const VariantParamsHook& variant_params,
                            const ProviderConfigExtensions* provider_extensions) {
    auto& results = bundle.problems;
    // From scratch, as the header promises for a failed file: a bundle
    // completed twice must not keep the first run's providers or hooks (or
    // its providers_loaded) beside the second run's failure, nor its
    // problems beside the second run's success.
    if (results.size() > bundle.settings_problems) {
        results.erase(results.begin() + static_cast<std::ptrdiff_t>(bundle.settings_problems),
                      results.end());
    }
    bundle.providers = ProvidersConfig{};
    bundle.providers_loaded = false;
    bundle.hooks = HooksConfig{};

    try {
        bundle.providers =
            LoadProvidersConfig(dir / "providers.json", variant_params, provider_extensions);
        bundle.providers_loaded = true;
    } catch (const std::exception& e) {
        results.push_back(Fatal("config_parse", e.what()));
    }

    try {
        bundle.hooks = LoadHooksConfig(dir / "hooks.json");
    } catch (const std::exception& e) {
        // Fatal: a hook action is shell code the
        // user opted into as a guardrail, and a parse error that silently
        // disabled the file's guard hooks would be the dangerous outcome.
        // Fatal names the problem; the user fixes or deletes the file.
        results.push_back(Fatal("config_parse", e.what()));
    }
}

ConfigBundle LoadConfigBundle(const std::filesystem::path& dir,
                              const VariantParamsHook& variant_params,
                              const ProviderConfigExtensions* provider_extensions) {
    ConfigBundle bundle = LoadSettingsBundle(dir);
    LoadRestOfConfigBundle(bundle, dir, variant_params, provider_extensions);
    return bundle;
}

}  // namespace minimal::config
