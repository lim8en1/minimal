#pragma once

// Plugin extensions to config parsing. Core parses only its own shapes; a
// backend plugin checks or rewrites the keys of its own entries here
// (provider-openai's options, provider-anthropic's thinking variants).
//
//   - A ProviderEntryTranslator rewrites one providers.json entry into core's
//     shape BEFORE core parses it. Translators run in registration order; each
//     sees the previous one's output. Throw to reject the entry (a config
//     error, naming `where`).
//
// Filled once, during plugin load (minimal_plugin_register_provider_config_
// extensions), before providers.json is read; read-only afterwards.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>


namespace minimal::config {

class ProviderEntryTranslator {
public:
    virtual ~ProviderEntryTranslator() = default;
    virtual void Translate(nlohmann::json& entry, const std::string& where) const = 0;
};

class ProviderConfigExtensions {
public:
    void AddTranslator(std::shared_ptr<const ProviderEntryTranslator> translator);

    // Applies every translator to `entry`, in registration order.
    void Translate(nlohmann::json& entry, const std::string& where) const;

    // The backends the loaded plugins register (the provider factories'
    // kinds), set once after plugin load. Until then -- or never, for a
    // caller that loads no plugins -- every backend counts as loaded and
    // every entry is parsed strictly.
    void SetLoadedBackends(std::vector<std::string> kinds) { loaded_backends_ = std::move(kinds); }
    bool BackendLoaded(const std::string& backend) const;

    // Plugin-loader bookkeeping (the registration window and rollback).
    void SetAttribution(std::string plugin_name) { attribution_ = std::move(plugin_name); }
    void ClearAttribution() { attribution_.clear(); }
    void RemoveByAttribution(std::string plugin_name);
    std::vector<std::string> OwnedBy(const std::string& plugin_name) const;

private:
    struct Owned {
        std::string plugin;
        std::shared_ptr<const ProviderEntryTranslator> value;
    };
    std::vector<Owned> translators_;
    std::string attribution_;
    std::optional<std::vector<std::string>> loaded_backends_;
};

}  // namespace minimal::config
