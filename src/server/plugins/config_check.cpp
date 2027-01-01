#include "minimal/plugins/config_check.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <sstream>

#include "minimal/agent/session_support_service.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/net_policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/plugins/policy.hpp"
#include "minimal/plugins/service_registry.hpp"

namespace minimal::plugins {
namespace {

// "host:port" of a URL, for messages: what the user would recognise. Never
// its userinfo -- `user:password@` is a credential, and these messages reach
// /config, the startup report and the log.
std::string HostOf(const std::string& url) {
    const auto scheme = url.find("://");
    const std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
    const auto end = url.find_first_of("/?#", start);
    std::string authority =
        url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (const auto at = authority.rfind('@'); at != std::string::npos) authority.erase(0, at + 1);
    return authority;
}

std::string StatusProblem(int status) {
    const std::string code = "HTTP " + std::to_string(status);
    if (status == 401 || status == 403) return code + ": the key was refused";   // NOLINT(readability-magic-numbers): HTTP status codes
    if (status == 404) return code + ": nothing at this URL -- a typo in the path?";   // NOLINT(readability-magic-numbers)
    if (status == 405) return code + ": this URL takes another method -- the wrong endpoint?";   // NOLINT(readability-magic-numbers)
    if (status >= 500) return code + ": the server failed";   // NOLINT(readability-magic-numbers)
    return code;
}

}  // namespace

ProbeResult ProbeHttp(const std::string& url, const std::string& authorization,
                      std::chrono::milliseconds timeout, const std::function<bool()>& cancelled,
                      bool expect_json, const std::optional<std::string>& post_body) {
    ProbeResult result;
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        result.problem = "not an http(s) URL";
        return result;
    }
    if (cancelled && cancelled()) {
        result.problem = "cancelled";
        return result;
    }
    // A share of a spent budget (remaining() truncates the last sub-ms to 0)
    // is no time at all -- never HttpClient's 0, which means uncapped.
    if (timeout <= std::chrono::milliseconds::zero()) {
        result.problem = "no time left to check";
        return result;
    }
    net::HttpRequest request;
    request.url = url;
    request.request_timeout = timeout;
    request.connect_timeout = std::min(timeout, common::kDefaultConnectTimeout);
    request.should_abort = cancelled;
    if (!authorization.empty()) request.headers.push_back({"Authorization", authorization});
    if (post_body) {
        request.headers.push_back({"Content-Type", "application/json"});
        request.body = *post_body;
    }
    net::HttpResponse response;
    try {
        const net::HttpClient client;
        response = post_body ? client.Post(request) : client.Get(request);
    } catch (const net::HttpError& error) {
        switch (error.kind()) {
            case net::HttpErrorKind::ConnectFailed:
                result.problem = "cannot connect to " + HostOf(url) + " (" + error.what() + ")";
                break;
            case net::HttpErrorKind::TlsHandshakeFailed:
            case net::HttpErrorKind::TlsCertificateError:
                // The message names the TLS failure itself (handshake or certificate).
                result.problem = HostOf(url) + ": " + error.what();
                break;
            case net::HttpErrorKind::Timeout:
                result.problem = HostOf(url) + " did not answer in time";
                break;
            case net::HttpErrorKind::Cancelled:
                result.problem = "cancelled";
                break;
            case net::HttpErrorKind::TransferFailed:
            case net::HttpErrorKind::LocalFailure:
                result.problem = error.what();
                break;
        }
        return result;
    } catch (const std::exception& error) {
        result.problem = error.what();
        return result;
    }
    result.status = response.status;
    result.body = nlohmann::json::parse(response.body, nullptr, /*allow_exceptions=*/false);
    // Kept apart from the value: a valid JSON `null` is still JSON.
    const bool is_json = !result.body.is_discarded();
    if (!is_json) result.body = nullptr;
    if (!common::IsSuccessStatus(response.status)) {
        result.problem = StatusProblem(response.status);
        if (result.body.is_object()) {
            // An API's own words, when it gave some ({"error": {"message"}}).
            const auto& error = result.body.contains("error") ? result.body.at("error") : result.body;
            const auto quote = [&result](const std::string& words) {
                std::string clipped = common::TruncateUtf8Bytes(words, kMaxProbeErrorQuoteBytes);
                if (clipped.size() < words.size()) clipped += "...";
                result.problem += " (" + clipped + ")";
            };
            if (error.is_object() && error.contains("message") && error.at("message").is_string()) {
                quote(error.at("message").get<std::string>());
            } else if (error.is_string()) {
                quote(error.get<std::string>());
            }
        }
        return result;
    }
    if (expect_json && !is_json) {
        result.problem = "answered, but not as an API (not JSON) -- the wrong URL?";
        return result;
    }
    result.ok = true;
    return result;
}

std::optional<std::string> ModelRefProblem(const ServiceRegistry* services, const std::string& ref) {
    if (services == nullptr) return "not checked: the plugin is not running";
    auto* support = static_cast<agent::SessionSupportService*>(
        services->Find(agent::kSessionSupportServiceName));
    if (support == nullptr) return "not checked: the server offers no model resolution";
    const std::string problem = support->ModelRefProblem(ref);
    return problem.empty() ? std::nullopt : std::optional<std::string>(problem);
}

std::optional<std::string> ResolveKey(const ServiceRegistry* services, const std::string& ref,
                                      const std::string& url, std::string& value) {
    value.clear();
    if (ref.empty()) return std::nullopt;
    try {
        const config::SecretResolver* resolver =
            services != nullptr ? static_cast<const config::SecretResolver*>(
                                      services->Find(config::kSecretsServiceName))
                                : nullptr;
        const config::SecretResolver fallback;
        const auto handle = (resolver != nullptr ? *resolver : fallback).Bind(ref, url);
        if (handle.configured()) value = handle.Get().value;
        return std::nullopt;
    } catch (const std::exception& error) {
        return std::string(error.what());
    }
}

std::optional<std::string> ExecutableProblem(const std::string& program) {
    if (program.empty()) return "no program named";
    const auto runnable = [](const std::filesystem::path& path) {
        std::error_code ec;
        return std::filesystem::is_regular_file(path, ec) && ::access(path.c_str(), X_OK) == 0;
    };
    if (program.find('/') != std::string::npos) {
        std::error_code ec;
        if (!std::filesystem::exists(program, ec)) return "no such file: " + program;
        if (!runnable(program)) return program + " is not executable";
        return std::nullopt;
    }
    const char* path = std::getenv("PATH");
    std::stringstream dirs(path != nullptr ? path : "");
    for (std::string dir; std::getline(dirs, dir, ':');) {
        if (!dir.empty() && runnable(std::filesystem::path(dir) / program)) return std::nullopt;
    }
    return program + " is not on PATH";
}

}  // namespace minimal::plugins
