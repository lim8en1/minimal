#pragma once

// The `plugins` endpoint: plugin configuration for a running server, over
// the generic PluginCall channel (PluginCall("plugins", <method>, <json>)).
// Core provides it -- it needs every plugin's record and config symbols, and
// the file each plugin registered with -- under PluginEndpointServiceName
// ("plugins"), between LoadAll and Seal.
//
// Methods (payloads and answers are JSON):
//   list                      [{name, kind, enabled, enabled_in_file, loaded, configurable,
//                              provides: {label: [names]}, set, pending,
//                              unselected?}] -- every core file and plugin;
//                              enabled_in_file differs from enabled after a
//                              toggle, until the restart that applies it
//   check {name}              runs the plugin's config check again (also run
//                             after every save): {started: true}, or an error
//                             for a plugin with no check
//   enable {name, enabled}    sets the plugin's plugins.json entry; applied at
//                             the next server start ({applied: "restart"}). A
//                             disable that would leave no usable provider for
//                             providers.json is refused, saying which
//   describe {name}           {name, file, enabled, loaded, schema, config,
//                              effective: {path: value}, pending: [paths],
//                              unused: {path: why}} -- fields whose "when" is
//                              unmet, so they do nothing right now
//   set {name, key, value}    or {name, key, text} (text parsed by the field's
//                             type); validated by the plugin, written, applied
//   unset {name, key}
// set/unset answer {applied: "live" | "restart" | "none", changed: [...]}
// -- "live" when every changed field is live and the plugin took it
// (minimal_plugin_reconfigure); "restart" when the change waits for one
// (with "reconfigure_error" when the plugin refused it, and for a core file
// "live_applied": [paths] when its live fields were taken anyway);
// "none" when nothing the plugin uses changed (with "unused": {path: why}
// for a field saved while its condition is unmet); "not_running" (with a
// "reason") for a disabled plugin or one that failed to load -- it reads the
// file when it starts.
// A refusal answers {error: "..."}.
//
// "pending" lists the fields whose file value differs from what the plugin
// is running with: the changes a restart would bring.
//
// Core files (CoreConfigFile: settings.json) are entries too, named by
// their file name -- which no plugin stem can be. Their rows carry
// kind: "core" (plugins: "plugin"); describe/set/unset work as for a
// plugin -- its live fields apply at once when the file has a `reconfigure`,
// even beside a change that waits for a restart (a plugin's apply only when
// every changed field is live) -- and enable refuses them. A core
// field whose values are plugin names (settings.json's permissions.advisor) is
// described as an enum over the plugins that registered under its label,
// and a plugin row registering under that label carries
// "unselected": [{file, field}] while the field names another.
//
// "checks" (describe; a summary in list) is the plugin's last config check
// (minimal_plugin_check_config) -- {state: "running" | "done", at,
// results: [{path, level, message}]} -- or null for a plugin without one.
// Checks run on the endpoint's own thread, never inside a request: a slow
// probe holds up nothing, and a newer save cancels the check in flight.

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <thread>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/plugin_config_store.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::plugins {

inline constexpr const char* kPluginConfigEndpointName = "plugins";

// A core config file the endpoint edits beside the plugins' own.
struct CoreConfigFile {
    std::string name;             // its file name, the entry's name ("settings.json")
    std::filesystem::path path;   // absolute
    nlohmann::json schema;        // config::DescribeConfig over the file's own parser
    // "" when the parser accepts the value, else its message.
    std::function<std::string(const nlohmann::json&)> validate;
    // Fields naming a plugin: {field path: registry label} ("advisor":
    // "advisor"), offered as a choice of the plugins registered under it.
    std::map<std::string, std::string> plugin_choices;
    // Takes the live fields (the schema's apply) of a saved file in which
    // one changed, the rest of it unread: true when the server now runs
    // with them, else false with `error`. Unlike a plugin's
    // minimal_plugin_reconfigure it is asked beside restart-only changes
    // too, so a field marked live is live whatever else is pending. Unset:
    // every change waits for a restart.
    std::function<bool(const nlohmann::json& file, std::string& error)> reconfigure;
};

// The `"permissions"` member every plugins.d/<plugin>.json may carry: the
// operator's permission slice for that plugin's tools. Core peels it off
// before the plugin's own parser sees the file, so the plugin's schema and
// validator never meet it; these supply its form field and its check.
struct PermissionsField {
    // The field (DescribeConfig shape) for `plugin`, or null when the plugin
    // owns no tools' permissions.
    std::function<nlohmann::json(const std::string& plugin)> describe;
    // "" when `slice` is valid for `plugin`, else why not.
    std::function<std::string(const std::string& plugin, const nlohmann::json& slice)> validate;
};

class PluginConfigEndpoint final : public PluginEndpoint {
public:
    // The backends providers.json's models use, read when asked (the file
    // may have changed since startup): what a disable must leave registered.
    using BackendsInUse = std::function<std::set<std::string>()>;

    // `records` and `candidates` from the same LoadAll, matched by file.
    // `services`: the host's, handed to a running plugin's config check.
    // `core_files`: read once here, as the server started with them.
    PluginConfigEndpoint(std::filesystem::path config_dir, const std::vector<PluginRecord>& records,
                         const std::vector<PluginCandidate>& candidates,
                         BackendsInUse backends_in_use = {},
                         const ServiceRegistry* services = nullptr,
                         std::vector<CoreConfigFile> core_files = {},
                         PermissionsField permissions = {});
    // Cancels the check in flight and waits for it (Stop).
    ~PluginConfigEndpoint() override;
    // Cancels the check in flight, drops the queued ones and joins the check
    // thread. Call it before the session registry and the plugins go away:
    // a running check reaches both. Idempotent.
    void Stop();
    PluginConfigEndpoint(const PluginConfigEndpoint&) = delete;
    PluginConfigEndpoint& operator=(const PluginConfigEndpoint&) = delete;

    std::string Call(const std::string& method, const std::string& json_payload) override;
    bool Subscribe(const std::string&, const std::string&,
                   std::shared_ptr<PluginSubscriptionSink>) override {
        return false;
    }

private:
    struct Entry {
        std::string name;  // the module's stem (plugins.d/<name>.json), or a core file's name
        // The plugin's declared name (minimal_plugin_name), which registries
        // and settings.json key on -- not always the stem. The stem for a
        // plugin never loaded (it declared nothing) and for a core file.
        std::string declared_name;
        std::string file;  // the module's basename, its plugins.json key; "" for a core file
        bool core = false;
        std::filesystem::path path;  // the config file
        std::string label;           // as messages name it ("plugins.d/memory.json")
        Provenance provenance = Provenance::User;
        bool enabled = false;
        bool loaded = false;
        std::vector<std::string> provider_kinds;  // the backends it registered
        nlohmann::json provides;                  // {registry label: [names]}
        PluginConfigSymbols symbols;
        // "" when the value is accepted, else why not. Unset: anything goes.
        std::function<std::string(const nlohmann::json&)> validate;
        // The `permissions` member's form field (null: none) and its check.
        nlohmann::json permissions_field;
        std::function<std::string(const nlohmann::json&)> validate_permissions;
        std::map<std::string, std::string> plugin_choices;  // CoreConfigFile's
        // CoreConfigFile's; a plugin's is symbols.reconfigure.
        std::function<bool(const nlohmann::json&, std::string&)> core_reconfigure;
        nlohmann::json schema;   // null: the plugin takes no configuration
        nlohmann::json applied;  // the config the plugin is running with
        // False for a disabled plugin whose config symbols are not resolved
        // yet: it is opened (from `module`) only when a request names it.
        bool inspected = true;
        std::filesystem::path module;
        // Why opening it for those symbols failed ("" when it did not).
        std::string inspect_error;
    };

    // schema/validate from entry.symbols.
    static void AdoptSymbols(Entry& entry);
    // Apply for a core file (CoreConfigFile::reconfigure).
    static nlohmann::json ApplyCore(Entry& entry, const nlohmann::json& file,
                                    const common::ConfigChange& change);
    // Opens a disabled plugin for its config symbols, once.
    static void Inspect(Entry& entry);

    Entry& Require(const nlohmann::json& request);
    // The plugin by name, configurable or not; a disabled one is opened for
    // its config symbols (Inspect).
    Entry& Find(const nlohmann::json& request);
    // The same, never opening anything: for what needs no symbols (enable).
    Entry& Lookup(const nlohmann::json& request);
    // plugins.json's enabled value for each plugin, as the file says now.
    std::map<std::string, bool> EnabledInFile() const;
    nlohmann::json SetEnabled(Entry& entry, bool enabled);

    // The plugin's last check, as describe/list show it (null: no check).
    struct CheckState {
        std::string state = "idle";
        std::uint64_t generation = 0;
        std::int64_t at_unix_ms = 0;
        nlohmann::json results = nlohmann::json::array();
    };
    // Queues a check of `file` for `entry`, cancelling the one in flight.
    // Cheap: called with mutex_ held, from the request that saved.
    // `on_demand`: the user asked (the `check` method), so probes that cost
    // money run too (ConfigCheckContext::on_demand).
    void StartCheck(const Entry& entry, const nlohmann::json& file, bool on_demand = false);
    nlohmann::json ChecksOf(const Entry& entry) const;
    void CheckLoop();
    nlohmann::json ReadFile(const Entry& entry) const;
    // The plugins that registered something under `label` (running ones).
    std::vector<std::string> PluginsRegisteredUnder(const std::string& label) const;
    // `entry`'s schema with each plugin_choices field made an enum of the
    // plugins registered under its label (plus the file's own value).
    nlohmann::json SchemaOf(const Entry& entry, const nlohmann::json& file) const;
    // The core fields naming another plugin where `entry` could be named.
    nlohmann::json UnselectedOf(const Entry& entry) const;
    nlohmann::json Describe(const Entry& entry) const;
    // Fields whose file value differs from what the running plugin uses;
    // none for a plugin that is not running.
    nlohmann::json Pending(const Entry& entry, const nlohmann::json& file) const;
    // Validates, writes and applies `next`.
    nlohmann::json Save(Entry& entry, const nlohmann::json& next);
    // Brings the running plugin to `file` where it can: {applied, changed}.
    nlohmann::json Apply(Entry& entry, const nlohmann::json& file);

    std::filesystem::path config_dir_;
    BackendsInUse backends_in_use_;
    const ServiceRegistry* services_;
    std::mutex mutex_;  // RPC threads call concurrently; one edit at a time
    std::map<std::string, Entry> entries_;

    // The checks: their own lock (never held with plugin code running), the
    // queue the thread below drains, and each plugin's last state.
    mutable std::mutex checks_mutex_;
    std::condition_variable checks_cv_;
    std::deque<std::function<void()>> check_queue_;
    std::map<std::string, CheckState> checks_;
    bool stopping_ = false;
    std::thread check_thread_;  // started at the end of the constructor body
};

}  // namespace minimal::plugins
