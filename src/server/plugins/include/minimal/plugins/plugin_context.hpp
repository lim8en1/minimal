#pragma once

// The context every registration hook in plugin_abi.h is handed: the plugin's
// own config, the service registry, its storage and data directory, and the
// startup warning sink.

#include <filesystem>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace minimal::plugins {

class PluginStorage;
class ServiceRegistry;

// Everything a plugin needs at REGISTRATION time, for every registration seam.
// A struct rather than loose parameters so a later addition stays
// source-compatible instead of forcing another signature change on every
// plugin author. (Per-invocation needs like the Logger travel in ToolContext,
// not here.)
//
// LIFETIME: the reference a hook receives is valid for that call only -- the
// loader builds the context on its own stack for the registration hooks, and
// minimal_plugin_register_project_commands gets a copy the loader keeps,
// called again per project root (there report_warning logs: the load
// report it fed is over). Copy what outlives the hook (the config,
// report_warning) and keep the pointers it carries (services, storage:
// process-lifetime objects), never the context's address.
struct PluginRegistrationContext {
    // This plugin's own configuration, verbatim: the object in its own file,
    // <config dir>/plugins.d/<stem>.json --
    //   plugins.d/tools-bash.json:  {"max_background_tasks": 4}
    // -- and only this plugin's, without core's `permissions` member. The
    // plugin owns its file's shape, and labels its messages with
    // common::PluginConfigLabel(kPluginConfigDirName, "<name>"). Empty when the
    // file does not exist (a runtime condition, not an error). A plugin that
    // reads it must declare its schema (MINIMAL_PLUGIN_CONFIG_SCHEMA, or any
    // other config symbol below): one with none takes no settings, and core
    // refuses any key in its file but `permissions` and "//" comments.
    nlohmann::json config = nlohmann::json::object();

    // The cross-plugin service registry, for plugins that CONSUME another
    // plugin's services as well as for the provider itself. Capture the pointer
    // at registration and resolve with Find() lazily at use time -- never at
    // registration: plugin load order is file order, so a consumer can load
    // before its provider. Null when the host does not offer the seam (a test
    // exercising only other registries), which a consumer treats as "no
    // services", not as an error.
    ServiceRegistry* services = nullptr;

    // Per-plugin persistent KV storage, namespaced by this plugin's name --
    // pass the namespace as the first argument of every call. Isolation is by
    // that convention (plugin_storage.hpp): plugins are trusted code, and
    // nothing stops one naming another's namespace. Null when the host does not offer the seam, which a
    // plugin treats as "storage unavailable" and DEGRADES with a clear message,
    // not as a fatal condition. Values are opaque strings (serialize your own
    // JSON). For state that does not fit a KV shape, data_dir below is the
    // escape hatch.
    PluginStorage* storage = nullptr;

    // This plugin's own directory under the host's data dir, created by the
    // host before registration: <DataDir()>/plugins/<plugin_name>/. Empty when
    // the host does not provision one. The documented escape hatch for state
    // that does not fit the KV store -- a plugin may create its own database or
    // files here, inheriting the concurrency discipline as its own obligation
    // (WAL, a single-writer mutex).
    std::filesystem::path data_dir;

    // Reports a configuration problem the operator should see at startup --
    // a plugin that validates its own config files (the MCP plugin's
    // mcps.json/channels.json) calls this instead of failing registration
    // over one bad entry. Collected per plugin and printed by the startup
    // sanity check as Warnings, beside core's own findings. Collected during
    // registration only: the copy register_project_commands gets logs
    // instead (LIFETIME above). Null when the host collects nothing (a
    // test), which a plugin treats as "log it instead".
    std::function<void(const std::string&)> report_warning;
};

}  // namespace minimal::plugins
