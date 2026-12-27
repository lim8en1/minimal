#include "minimal/client/plugin_method_call.hpp"

#include <exception>

#include "minimal/client/plugins/client_plugin_loader.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/tui_bootstrap.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/plugins/plugin_refusal.hpp"

namespace minimal::client {

PluginMethodOutcome CallClientPluginMethod(SessionClient* client, const std::string& plugin,
                                           const std::string& method,
                                           const std::string& json_args) {
    using Kind = PluginMethodOutcome::Kind;
    // The plugins the TUI would load, as client-plugins.json enables them --
    // read only: a shell call never rewrites the file.
    plugins::ClientPluginConfig config;
    std::string contents;
    const auto candidates =
        DiscoverClientPluginCandidates(common::ConfigDir(), config, contents);

    // Only the methods hook runs, and the context offers the data path alone:
    // no other plugin code starts (cost-view's subscription, a view's
    // worker), so a call costs the dlopens and the method itself. The api is
    // declared first, so it outlives the methods holding its pointer.
    const auto api = plugins::MakeHostClientApi(client);
    plugins::ClientRegistries registries;
    plugins::ClientPluginLoader loader(registries, {.client_api = api.get()}, "methods");
    bool loaded = false;
    std::string load_error;
    std::string unnamed_failures;   // failed before their name was read
    for (const auto& record : loader.LoadAll(candidates)) {
        if (record.ok() || record.error.empty()) {
            if (record.ok() && record.name == plugin) loaded = true;
            continue;
        }
        if (record.name == plugin) {
            load_error = record.error;
        } else if (record.name.empty()) {
            unnamed_failures += (unnamed_failures.empty() ? "" : "; ") +
                                record.file.filename().string() + ": " + record.error;
        }
    }
    // A plugin that is there but failed to load says why: "no such plugin"
    // sent the user looking for a typo. One that failed before its name was
    // read (dlopen, the ABI gate) cannot be matched to the name asked for,
    // so the failures ride the "no such plugin" answer as a hint.
    if (!loaded && !load_error.empty()) {
        return {Kind::kFault, "client plugin " + plugin + " failed to load: " + load_error};
    }
    if (!loaded) {
        return {Kind::kNoPlugin, unnamed_failures.empty()
                                     ? std::string()
                                     : "client plugins that failed to load: " + unnamed_failures};
    }

    plugins::PluginMethod* handler = plugins::FindPluginMethod(registries.methods, plugin, method);
    if (handler == nullptr) {
        return {Kind::kRefused, "no call '" + method + "' on client plugin " + plugin};
    }
    // Plugin code is not trusted to return normally: a refusal is its answer,
    // anything else a fault -- the server's PluginCall rule, in this process.
    try {
        return {Kind::kAnswered, handler->Call(json_args)};
    } catch (const minimal::plugins::PluginRefusal& refusal) {
        return {Kind::kRefused, refusal.what()};
    } catch (const std::exception& error) {
        return {Kind::kFault, std::string("the plugin failed: ") + error.what()};
    } catch (...) {
        return {Kind::kFault, "the plugin failed with a non-standard exception"};
    }
}

}  // namespace minimal::client
