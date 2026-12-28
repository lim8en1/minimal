#include "minimal/agent/provider_resolver.hpp"

#include <algorithm>

#include <stdexcept>
#include <utility>

namespace minimal::agent {

ProviderResolver::ProviderResolver(const config::ProvidersConfig& catalog,
                                   const llm::ProviderFactoryRegistry& factories,
                                   common::Logger& logger)
    : catalog_(catalog), factories_(factories), cache_(factories, logger) {}

void CheckResponseFormatSupport(const AgentPreset& preset, const llm::LlmProvider& provider) {
    if (!preset.response_format) return;
    if (provider.response_schema_support() != llm::ResponseSchemaSupport::kNone) return;
    // Operator-facing: it names the entry, the backend and its dialect, the
    // three things that decide the support.
    std::string backend = "backend '" + preset.provider_kind + "'";
    if (!preset.provider.dialect.empty()) backend += ", dialect '" + preset.provider.dialect + "'";
    throw std::runtime_error("agent preset '" + (preset.key.empty() ? preset.name : preset.key) +
                             "' takes its replies in a set JSON form, and model '" +
                             preset.model_ref.str() + "' (" + backend +
                             ") cannot enforce one: it has no native structured outputs");
}

AgentPreset ProviderResolver::ResolveModel(AgentPreset preset,
                                           const std::optional<common::ModelRef>& model) const {
    if (!model) return preset;
    // Starting a session (a launch, a resume, a borrowed turn) never waits
    // on a catalog fetch: see ProvidersConfig::ResolveCached.
    const auto resolved = catalog_.ResolveCached(*model);
    if (resolved == nullptr) {
        throw std::runtime_error("unknown model '" + model->str() + "'; providers.json defines " +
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
    auto provider =
        cache_.GetOrCreate(preset.model_ref.provider, preset.provider_kind, preset.provider);
    if (provider == nullptr) {
        throw std::runtime_error("provider kind '" + preset.provider_kind +
                                 "' failed to construct");
    }
    CheckResponseFormatSupport(preset, *provider);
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
        error = "'" + std::string(provider_model) + "' resolves to nothing in providers.json";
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
        const auto& entries = catalog_.provider_entries();
        if (const auto entry = entries.find(ref->provider);
            entry != entries.end() && entry->second.discover) {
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
