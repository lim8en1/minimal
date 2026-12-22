#include "web_settings.hpp"

#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::tools_web {
namespace {

// RFC 4648 with padding, the encoding Basic auth's credentials take.
std::string Base64(std::string_view in) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    // NOLINTBEGIN(readability-magic-numbers): 3 bytes -> 4 sextets
    for (; i + 2 < in.size(); i += 3) {
        const auto n = (static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16) |
                       (static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8) |
                       static_cast<unsigned>(static_cast<unsigned char>(in[i + 2]));
        out += kAlphabet[(n >> 18) & 0x3F];
        out += kAlphabet[(n >> 12) & 0x3F];
        out += kAlphabet[(n >> 6) & 0x3F];
        out += kAlphabet[n & 0x3F];
    }
    if (const std::size_t rest = in.size() - i; rest > 0) {
        auto n = static_cast<unsigned>(static_cast<unsigned char>(in[i])) << 16;
        if (rest == 2) n |= static_cast<unsigned>(static_cast<unsigned char>(in[i + 1])) << 8;
        out += kAlphabet[(n >> 18) & 0x3F];
        out += kAlphabet[(n >> 12) & 0x3F];
        out += rest == 2 ? kAlphabet[(n >> 6) & 0x3F] : '=';
        out += '=';
    }
    // NOLINTEND(readability-magic-numbers)
    return out;
}

}  // namespace

WebSettings ParseWebSettings(const nlohmann::json& config,
                             const config::SecretResolver* secrets) {
    WebSettings settings;
    constexpr std::int64_t kIntMax = std::numeric_limits<int>::max();
    config::Reader root(config, common::PluginConfigLabel(common::kPluginConfigDirName, "tools-web"));
    const auto positive_int = [&](config::Reader& section, const char* key, int& target) {
        target = static_cast<int>(section.Int(key, target, 1, kIntMax));
    };

    // Live: the limits, read per call; the tool definitions quote none of
    // them (a result states the limit it applied). Restart: the URL and its
    // key (the permission model is keyed by the backend's host) and the SSRF
    // switch.
    config::Reader fetch = root.Object("fetch");
    fetch.Describe("timeout_ms", {"Hard wall-clock bound on one fetch.", config::ApplyPolicy::kLive});
    fetch.Describe("max_redirects", {"Redirect follow limit.", config::ApplyPolicy::kLive});
    fetch.Describe("default_max_bytes", {"Text returned when the model supplies no max_bytes.",
                                         config::ApplyPolicy::kLive});
    fetch.Describe("max_bytes", {"Ceiling on the model-supplied max_bytes.",
                                 config::ApplyPolicy::kLive});
    fetch.Describe("allow_private_hosts",
                   {"Allow loopback/private/link-local hosts (incl. cloud metadata) -- the URL "
                    "comes from the model. Only for a trusted internal network."});
    positive_int(fetch, "timeout_ms", settings.fetch_timeout_ms);
    positive_int(fetch, "max_redirects", settings.fetch_max_redirects);
    positive_int(fetch, "default_max_bytes", settings.fetch_default_max_bytes);
    positive_int(fetch, "max_bytes", settings.fetch_max_bytes);
    settings.fetch_allow_private_hosts =
        fetch.Bool("allow_private_hosts", settings.fetch_allow_private_hosts);
    fetch.Finish();
    // A ceiling below the default would clamp every fetch that supplied no
    // max_bytes -- the configuration contradicting itself.
    if (settings.fetch_max_bytes < settings.fetch_default_max_bytes) {
        root.Fail("fetch.max_bytes", "must not be below fetch.default_max_bytes");
    }

    config::Reader search = root.Object("search");
    search.Describe("api_url", {"Search backend, queried as GET <url>?q=...&count=...; empty = no "
                                "web_search tool. SearXNG: "
                                "http://localhost:8888/search?format=json"});
    search.Describe("api_key", {"Key reference sent as Authorization (see auth); unset = no "
                                "header.",
                                config::ApplyPolicy::kRestart, /*secret=*/true});
    search.Describe("auth", {"How api_key is sent: bearer (the key) or basic (api_key is "
                             "user:password).",
                             config::ApplyPolicy::kRestart});
    search.Describe("default_max_results", {"Result count when the model supplies none.",
                                            config::ApplyPolicy::kLive});
    search.Describe("max_results", {"Ceiling on the result count.", config::ApplyPolicy::kLive});
    search.Describe("timeout_ms", {"Hard wall-clock bound on one search.",
                                   config::ApplyPolicy::kLive});
    // Without a backend there is no web_search tool: nothing else under
    // search does anything.
    for (const char* key :
         {"api_key", "auth", "default_max_results", "max_results", "timeout_ms"}) {
        search.RelevantWhenSet(key, "api_url");
    }
    settings.search_api_url = search.String("api_url", settings.search_api_url);
    settings.search_api_key_ref = search.String("api_key", settings.search_api_key_ref);
    settings.search_auth = search.Enum("auth", "bearer", {"bearer", "basic"}) == "basic"
                               ? SearchAuth::kBasic
                               : SearchAuth::kBearer;
    positive_int(search, "default_max_results", settings.search_default_max_results);
    positive_int(search, "max_results", settings.search_max_results);
    positive_int(search, "timeout_ms", settings.search_timeout_ms);
    search.Finish();
    // Same contradiction as fetch's pair: every search that supplied no
    // max_results would be capped, and told it had asked for more. Only with
    // a backend: without api_url there is no web_search tool, and the block
    // declares these fields irrelevant -- they must not fail a load either.
    if (!settings.search_api_url.empty() &&
        settings.search_max_results < settings.search_default_max_results) {
        root.Fail("search.max_results", "must not be below search.default_max_results");
    }
    root.Finish();

    static const config::SecretResolver kDefaultSecrets;
    try {
        settings.search_api_key = (secrets != nullptr ? *secrets : kDefaultSecrets)
                                      .Bind(settings.search_api_key_ref, settings.search_api_url);
    } catch (const std::exception& error) {
        search.Fail("api_key", error.what());
    }
    // Basic with no key would send no header at all: the setting saying one
    // thing and the requests another.
    if (settings.search_auth == SearchAuth::kBasic && !settings.search_api_key.configured()) {
        search.Fail("auth", "basic needs search.api_key (a user:password reference)");
    }
    return settings;
}

std::string SearchAuthorization(const WebSettings& settings) {
    if (!settings.search_api_key.configured()) return "";
    const std::string key = settings.search_api_key.Get().value;
    if (settings.search_auth == SearchAuth::kBearer) return "Bearer " + key;
    // Checked here, not at parse: the secret is read per use, and the value
    // must never appear in the message.
    if (key.find(':') == std::string::npos) {
        throw std::runtime_error("search.api_key: basic auth needs the key as user:password");
    }
    return "Basic " + Base64(key);
}

}  // namespace minimal::tools_web
