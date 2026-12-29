#include "minimal/config/provider_config_extensions.hpp"

#include <algorithm>
#include <utility>

namespace minimal::config {

void ProviderConfigExtensions::AddTranslator(
    std::shared_ptr<const ProviderEntryTranslator> translator) {
    if (translator) translators_.push_back({attribution_, std::move(translator)});
}

void ProviderConfigExtensions::Translate(nlohmann::json& entry, const std::string& where) const {
    for (const auto& translator : translators_) translator.value->Translate(entry, where);
}

bool ProviderConfigExtensions::BackendLoaded(const std::string& backend) const {
    return !loaded_backends_ ||
           std::find(loaded_backends_->begin(), loaded_backends_->end(), backend) !=
               loaded_backends_->end();
}

void ProviderConfigExtensions::RemoveByAttribution(std::string plugin_name) {
    const auto owned = [&](const Owned& entry) { return entry.plugin == plugin_name; };
    translators_.erase(std::remove_if(translators_.begin(), translators_.end(), owned),
                       translators_.end());
}

std::vector<std::string> ProviderConfigExtensions::OwnedBy(const std::string& plugin_name) const {
    std::vector<std::string> out;
    for (const auto& entry : translators_) {
        if (entry.plugin == plugin_name) out.push_back("providers.json translator");
    }
    return out;
}

}  // namespace minimal::config
