// tools-web -- web_fetch and web_search.
//
// One plugin, two tools: they share the HTTP client, the settings parsing,
// the URL policy, and (for web_fetch) the truncation path -- splitting them
// would duplicate all of it for a genuinely small feature. web_search is
// generic: the search API's wire shape is a backend plugin's
// (include/minimal/ext/tools-web/search_backend.hpp; search-searxng,
// search-brave, search-ateve), found by search.backend's name. It
// registers only when its API is configured (search.api_url is
// restart-only, so registration time decides it): a tool that can only
// answer "not configured" spends the model's calls and tempts it to edit the
// operator's config. The operator finds the gap in the config check
// ("web search is off").
//
// Both tools are governed by this plugin's own permission model
// (host_permission_model.hpp, defaults in permission.hpp): per-host rules,
// so allowing a few documentation hosts does not allow fetching arbitrary
// URLs, and nothing about bash or files is involved.
//
// Result size: nothing tool-local is needed beyond HttpClient's own 8 MiB
// buffered-response cap -- the agent loop caps every tool's persisted
// result at one central chokepoint (agent_loop.cpp, "cap tool RESULTS"),
// regardless of which tool produced it.

#include <algorithm>
#include <chrono>
#include <variant>

#include "minimal/common/live_value.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool_registry.hpp"

#include "fetch_tool.hpp"
#include "host_permission_model.hpp"
#include "search_tool.hpp"
#include "web_settings.hpp"

namespace {

using minimal::tools_web::WebSettings;

// The settings both tools read per call, and the secret resolver the parse
// binds search.api_key through -- kept for reconfigure, which gets no context.
struct Live {
    std::shared_ptr<minimal::common::LiveValue<WebSettings>> settings;
    const minimal::config::SecretResolver* secrets = nullptr;
};

const minimal::config::SecretResolver* SecretsOf(const minimal::plugins::ServiceRegistry* services) {
    // core.secrets is core-provided before any plugin loads.
    return services != nullptr ? static_cast<const minimal::config::SecretResolver*>(
                                     services->Find(minimal::config::kSecretsServiceName))
                               : nullptr;
}

Live& State() {
    static Live state;
    return state;
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "tools-web"),
    [](const nlohmann::json& config) { (void)minimal::tools_web::ParseWebSettings(config); })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS("tools-web")

void minimal_plugin_register_tools(
    minimal::tools::ToolRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    const auto* secrets = SecretsOf(context.services);
    State().secrets = secrets;
    State().settings = std::make_shared<minimal::common::LiveValue<WebSettings>>(
        minimal::tools_web::ParseWebSettings(context.config, secrets));

    registry.Register(
        minimal::tools_web::MakeWebFetchTool(State().settings, minimal::net::HttpClient{}));
    if (!State().settings->Get()->search_api_url.empty()) {
        // The backend is not looked up here: its plugin may load after this
        // one. The tool finds it per search, once every plugin has loaded.
        registry.Register(minimal::tools_web::MakeWebSearchTool(
            State().settings, minimal::net::HttpClient{}, context.services));
    }
}

// Only "live" fields reach here (fetch.timeout_ms, fetch.max_redirects,
// search.timeout_ms), so swapping the whole parsed struct changes nothing
// else: the descriptions the tools were built with stay true.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    if (!State().settings) {
        error = "tools-web is not registered";
        return false;
    }
    try {
        State().settings->Set(minimal::tools_web::ParseWebSettings(config, State().secrets));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

// Per-host rules for this plugin's own tools (host_permission_model.hpp,
// defaults in permission.hpp).
void minimal_plugin_register_permission_models(
    minimal::tools::PermissionModelRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    registry.Register(minimal::tools_web::MakeHostPermissionModel(
        minimal::tools_web::ParseWebSettings(context.config)));
}

// The search backend is loaded and takes its options; the API answers a
// query, with its key, in a shape the backend reads.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext& context,
                                 nlohmann::json& out) {
    using minimal::tools_web::SearchFailure;
    minimal::plugins::CheckReport report;
    const auto settings = minimal::tools_web::ParseWebSettings(config, SecretsOf(context.services));
    const auto done = [&] { out = report.rows(); };
    if (settings.search_api_url.empty()) {
        report.Ok("search.api_url", "web search is off (no search API)");
        return done();
    }
    // Only the running host knows which backends loaded.
    if (context.services == nullptr) {
        report.Warn("search.backend", "not checked: tools-web is not running");
        return done();
    }
    std::string problem;
    const auto* backend =
        minimal::tools_web::FindSearchBackend(context.services, settings.search_backend, problem);
    if (backend == nullptr) {
        report.Fail("search.backend", problem);
        return done();
    }
    // No transfer yet: the options, the key and the request a search would send.
    const minimal::tools_web::SearchQuery probe{"minimal", 1};
    if (auto prepared = minimal::tools_web::PrepareSearch(*backend, settings, probe);
        const auto* failure = std::get_if<SearchFailure>(&prepared)) {
        report.Fail(failure->field, failure->message);
        return done();
    }
    // A query may be billed (a paid search API): only when asked for (`c`).
    if (!context.on_demand) {
        report.Ok("search.api_url", "not queried on save (a search may cost) -- press c to check "
                                    "it for real");
        return done();
    }
    const auto timeout =
        std::min(std::chrono::milliseconds(settings.search_timeout_ms), context.remaining());
    // A spent budget leaves 0, which a request reads as no timeout at all.
    if (timeout <= std::chrono::milliseconds(0)) {
        report.Warn("search.api_url", "not queried: the check ran out of time");
        return done();
    }
    const auto outcome = minimal::tools_web::RunSearch(*backend, settings, probe, timeout,
                                                       context.cancelled, minimal::net::HttpClient{});
    if (const auto* failure = std::get_if<SearchFailure>(&outcome)) {
        // Cut short by the check itself (its budget, a newer save): the API
        // was not judged, so it is no error of search.api_url's.
        if (context.cancelled()) {
            report.Warn("search.api_url", "not queried: the check ran out of time or was cancelled");
        } else {
            report.Fail(failure->field.empty() ? "search.api_url" : failure->field,
                        failure->message);
        }
    } else {
        report.Ok("search.api_url", "answers a query");
    }
    done();
}

}  // extern "C"
