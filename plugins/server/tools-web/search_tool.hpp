#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <variant>

#include "minimal/common/live_value.hpp"
#include "minimal/ext/tools-web/search_backend.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool.hpp"
#include "web_settings.hpp"

namespace minimal::tools_web {

// Reads `live` once per call: a reconfigure swaps it under a running server.
// `services` is where the backend search.backend names is found, per call
// (null: none is).
std::unique_ptr<tools::Tool> MakeWebSearchTool(
    std::shared_ptr<const common::LiveValue<WebSettings>> live, net::HttpClient http,
    const plugins::ServiceRegistry* services);
// A fixed configuration (tests).
std::unique_ptr<tools::Tool> MakeWebSearchTool(WebSettings settings, net::HttpClient http,
                                               const plugins::ServiceRegistry* services = nullptr);

// The backend Provided as "tools-web.search.<name>", or null with `problem`
// saying so and naming the backends that are loaded (the operator's text).
const SearchBackend* FindSearchBackend(const plugins::ServiceRegistry* services,
                                       const std::string& name, std::string& problem);

// A search that did not produce results. Neither text holds the key or the
// API's response body.
struct SearchFailure {
    // The setting a config check blames ("search.api_key", "search.options",
    // "search.api_url", "search.backend" for a request off api_url's origin;
    // "" for a cancelled transfer).
    std::string field;
    // The operator's: names the setting, the backend, the transport's own
    // words (the config check, the server log).
    std::string message;
    // The model's: what it can do about it, and no config detail -- no
    // setting, file, backend or endpoint name (docs/PLUGINS.md, "What a tool
    // tells the model").
    std::string model;
};

// What the model is told when the search cannot run in this setup at all:
// the operator's to fix, not the model's to retry or work around in config.
// A tool reference: the tool resolves it to the name the model calls.
inline constexpr const char* kSearchUnavailable =
    "web search is not available in this setup -- use {tool:web_fetch} on a known URL, or tell "
    "the user";

// Everything before the transfer: the backend's options validated, the key
// read, the request built and checked (an http(s) URL on search.api_url's
// own host -- the one the permission model ruled on).
std::variant<SearchRequest, SearchFailure> PrepareSearch(const SearchBackend& backend,
                                                         const WebSettings& settings,
                                                         const SearchQuery& query);

// PrepareSearch, the transfer (bounded by `timeout`, aborted when
// `should_abort` turns true), and the backend's reading of the answer.
std::variant<SearchResults, SearchFailure> RunSearch(const SearchBackend& backend,
                                                     const WebSettings& settings,
                                                     const SearchQuery& query,
                                                     std::chrono::milliseconds timeout,
                                                     const std::function<bool()>& should_abort,
                                                     const net::HttpClient& http);

}  // namespace minimal::tools_web
