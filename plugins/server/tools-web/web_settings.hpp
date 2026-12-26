#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "minimal/common/secret_handle.hpp"
#include "minimal/config/secrets.hpp"
#include "policy.hpp"

namespace minimal::tools_web {

// This plugin's own config, the "config" object on its plugins.json entry --
// {"fetch": {...}, "search": {...}}. Same shape and rules as tools-search's
// SearchSettings: every field optional, missing values keep the struct's
// defaults, wrong values are errors, and the search half is legitimately
// absent (see below).
struct WebSettings {
    // web_fetch.
    int fetch_timeout_ms = static_cast<int>(kDefaultFetchTimeout.count());
    int fetch_max_redirects = kDefaultFetchMaxRedirects;
    // The text returned to the model is bounded: without a model-supplied
    // max_bytes, the first `fetch_default_max_bytes` bytes; a supplied value is
    // clamped to `fetch_max_bytes`. The overflow is spilled to a project-local
    // file the `read` tool can page through -- see fetch_tool.cpp.
    int fetch_default_max_bytes = kDefaultFetchDefaultMaxBytes;
    int fetch_max_bytes = kDefaultFetchMaxBytes;
    // Loopback/private/link-local hosts (including the cloud-metadata address
    // 169.254.169.254) are refused by default -- this tool takes a URL from
    // the MODEL. An operator running against a trusted internal network sets
    // this to reach it.
    bool fetch_allow_private_hosts = false;

    // web_search: one search API, `search_api_url`, spoken to by the backend
    // plugin `search_backend` names ("searxng" -> the service
    // "tools-web.search.searxng", search_backend.hpp). The backend owns the
    // wire shape and reads `search_options`; this plugin owns the rest. Empty
    // `search_api_url` means search is simply not configured: the plugin then
    // registers no web_search tool, rather than one that can only say so.
    std::string search_api_url;
    // Required with search_api_url. Not resolved here: the backend's plugin
    // may load after this one, so it is looked up per search.
    std::string search_backend;
    // The backend's own settings, an object, validated by the backend
    // (SearchBackend::ValidateOptions) before each search and by the config
    // check.
    nlohmann::json search_options = nlohmann::json::object();
    // A key reference, the same syntax providers.json's api_key takes
    // ("env:NAME", "secret:NAME", "secret:<plugin>:NAME", or a literal --
    // config/secrets.hpp). Read per search and handed to the backend, which
    // decides how it is sent.
    std::string search_api_key_ref;
    int search_default_max_results = kDefaultSearchDefaultMaxResults;
    int search_max_results = kDefaultSearchMaxResults;
    int search_timeout_ms = static_cast<int>(kDefaultSearchTimeout.count());

    // search_api_key_ref bound at parse time, read per search (a secret
    // stored later reaches the next search). Unconfigured when no key is set;
    // that is not an error here (a local SearXNG instance needs none; a
    // backend whose API needs one says so when it builds a request).
    common::SecretHandle search_api_key;
};

// Strict (config::ConfigError naming the field, unknown fields included).
// Throws if search.api_key is malformed -- a silently empty key fails later
// as a cryptic 401 instead of a clear startup error. Never throws for search being simply
// unconfigured (search_api_url empty). `secrets` null = the default resolver
// (the operator's store, no plugin namespaces).
WebSettings ParseWebSettings(const nlohmann::json& config,
                             const config::SecretResolver* secrets = nullptr);

}  // namespace minimal::tools_web
