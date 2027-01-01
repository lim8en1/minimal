#include "minimal/agent/provider_resolver.hpp"

#include <algorithm>

#include <stdexcept>
#include <utility>

#include "minimal/agent/unknown_selection.hpp"

namespace minimal::agent {

ProviderResolver::ProviderResolver(const config::ProvidersConfig& catalog,
                                   const llm::ProviderFactoryRegistry& factories,
                                   common::Logger& logger)
    : catalog_(catalog), factories_(factories), cache_(factories, logger) {}

AgentPreset ProviderResolver::ResolveModel(AgentPreset preset,
                                           const std::optional<common::ModelRef>& model) const {
    if (!model) return preset;
    // Starting a session (a launch, a resume, a borrowed turn) never waits
    // on a catalog fetch: see ProvidersConfig::ResolveCached.
    const auto resolved = catalog_.ResolveCached(*model);
    if (resolved == nullptr) {
        throw UnknownSelection(UnknownSelection::Kind::kModel,
                               "unknown model '" + model->str() + "'; providers.json defines " +
                                   config::DescribeModels(catalog_) +
                                   config::DescribeDiscovery(catalog_, model->provider));
    }
    ApplyModel(preset, *resolved);
    return preset;
}

std::shared_ptr<llm::LlmProvider> ProviderResolver::Acquire(const AgentPreset& preset) {
    // A preset only reaches here with an entry that parsed, so an unregistered
    // kind means a plugin is missing or disabled -- named, because the symptom
    // otherwise is a turn that fails for no stated reason.
    if (!factories_.Has(preset.provider_kind)) {
        throw std::runtime_error("agent preset '" + preset.name + "' needs provider kind '" +
                                 preset.provider_kind + "', which no loaded plugin registered");
    }
    std::shared_ptr<llm::LlmProvider> provider;
    try {
        provider =
            cache_.GetOrCreate(preset.model_ref.provider, preset.provider_kind, preset.provider);
    } catch (const std::exception&) {
        throw;
    } catch (...) {
        // A plugin factory's non-standard throw, as the documented error.
        provider = nullptr;
    }
    if (provider == nullptr) {
        throw std::runtime_error("provider kind '" + preset.provider_kind +
                                 "' failed to construct");
    }
    return provider;
}

std::optional<ResolvedLlm> ProviderResolver::ResolveLlm(std::string_view provider_model,
                                                        std::string& error) {
    const auto ref = common::SplitModelRef(provider_model);
    if (!ref) {
        error = "'" + std::string(provider_model) + "' is not a <provider>/<model> reference";
        return std::nullopt;
    }
    auto model = catalog_.ResolveCached(*ref);  // during startup: never a fetch
    if (model == nullptr) {
        // An entry left out at parse for its unregistered backend: named, as
        // ModelRefProblem names it.
        const auto& unavailable = catalog_.unavailable_entries();
        if (const auto skipped = unavailable.find(ref->provider); skipped != unavailable.end()) {
            error = "'" + std::string(provider_model) + "' needs backend '" + skipped->second +
                    "', which no loaded plugin registers";
            return std::nullopt;
        }
        error = "'" + std::string(provider_model) + "' resolves to nothing in providers.json";
        return std::nullopt;
    }
    // No factory at all is a missing plugin, not a failed construction:
    // named, as Acquire and ModelRefProblem name it.
    if (!factories_.Has(model->backend)) {
        error = "'" + std::string(provider_model) + "' needs backend '" + model->backend +
                "', which no loaded plugin registers";
        return std::nullopt;
    }
    // A factory may refuse the entry (provider-openai: a dialect no loaded
    // plugin provides); this path reports through `error`, never by throwing
    // -- its callers run during startup.
    std::shared_ptr<llm::LlmProvider> provider;
    try {
        provider = cache_.GetOrCreate(ref->provider, model->backend, model->provider);
    } catch (const std::exception& failure) {
        error = "'" + std::string(provider_model) + "' failed to construct a provider: " +
                failure.what();
        return std::nullopt;
    } catch (...) {
        // A plugin factory's non-standard throw: still this path's error, never
        // an exception out of a startup caller.
        error = "'" + std::string(provider_model) +
                "' failed to construct a provider (a non-standard exception)";
        return std::nullopt;
    }
    if (provider == nullptr) {
        error = "'" + std::string(provider_model) + "' failed to construct a provider";
        return std::nullopt;
    }
    return ResolvedLlm{std::move(provider), std::move(model)};
}

std::string ProviderResolver::ModelRefProblem(std::string_view provider_model) const {
    const auto ref = common::SplitModelRef(provider_model);
    if (!ref) return "'" + std::string(provider_model) + "' is not a <provider>/<model> reference";
    const auto model = catalog_.Resolve(*ref);
    if (model == nullptr) {
        // A discover entry's model may be one only its listing names, and a
        // check cannot always reach the listing (none yet at startup): such a
        // model is unverified, not unset -- the carve-out the default_model
        // check makes.
        // An entry left out at parse because no loaded plugin registers its
        // backend is not in provider_entries: name the backend, not a miss.
        const auto& unavailable = catalog_.unavailable_entries();
        if (const auto skipped = unavailable.find(ref->provider); skipped != unavailable.end()) {
            return "'" + std::string(provider_model) + "' needs backend '" + skipped->second +
                   "', which no loaded plugin registers";
        }
        const auto& entries = catalog_.provider_entries();
        if (const auto entry = entries.find(ref->provider);
            entry != entries.end() && entry->second.discover) {
            // Whatever the listing says, no model of an entry whose backend
            // no loaded plugin registers can run: that is the problem to name.
            const auto kinds = factories_.kinds();
            if (std::find(kinds.begin(), kinds.end(), entry->second.backend) == kinds.end()) {
                return "'" + std::string(provider_model) + "' needs backend '" +
                       entry->second.backend + "', which no loaded plugin registers";
            }
            return "not checked: '" + std::string(provider_model) + "' is not in provider '" +
                   ref->provider +
                   "'s static model list or its cached listing; only a listing that names it "
                   "confirms it";
        }
        return "'" + std::string(provider_model) + "' resolves to nothing in providers.json";
    }
    const auto kinds = factories_.kinds();
    if (std::find(kinds.begin(), kinds.end(), model->backend) == kinds.end()) {
        return "'" + std::string(provider_model) + "' needs backend '" + model->backend +
               "', which no loaded plugin registers";
    }
    return {};
}

bool ProviderResolver::SameConnection(const AgentPreset& a, const AgentPreset& b) {
    return a.model_ref.provider == b.model_ref.provider && a.provider_kind == b.provider_kind &&
           a.provider.base_url == b.provider.base_url && a.provider.api_key == b.provider.api_key;  // same reference, not same value
}

}  // namespace minimal::agent
