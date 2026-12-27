#include "brave_importer.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "key_form.hpp"

namespace minimal::search_brave {
namespace {

using config::ImportedSecret;
using config::SecretImportError;

constexpr std::string_view kHeader = "X-Subscription-Token";  // the only header the API reads
constexpr std::string_view kApiHost = "api.search.brave.com";
constexpr std::string_view kHttps = "https://";
constexpr const char* kSecretName = "brave";
// The web search endpoint under the export's base_url (".../res/v1").
constexpr std::string_view kWebSearchPath = "/web/search";

const std::string* StringAt(const nlohmann::json& document, const char* key) {
    if (!document.is_object()) return nullptr;
    const auto it = document.find(key);
    return it != document.end() && it->is_string() ? it->get_ptr<const std::string*>() : nullptr;
}

std::string ToLower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// "host[:port]" of an "<scheme>://host[:port]/..." URL; "" when there is none.
std::string Authority(std::string_view url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) return "";
    const std::string_view rest = url.substr(scheme_end + 3);
    return std::string(rest.substr(0, rest.find_first_of("/?#")));
}

// Exactly the API's host, on https's own port -- spelled out or not. Not a
// subdomain, not a lookalike, not another port: the export names none.
bool OnApiHost(std::string_view url) {
    const std::string authority = ToLower(Authority(url));
    return authority == kApiHost || authority == std::string(kApiHost) + ":443";
}

// The URL is printed inside shell commands the user copies, and it comes from
// a downloaded file: only characters that need no quoting are taken. ASCII
// by hand: std::isalnum follows the locale, under which a byte >= 0x80 may
// count as a letter.
bool PlainHttpsUrl(std::string_view url) {
    return url.rfind(kHttps, 0) == 0 && url.size() > kHttps.size() &&
           std::all_of(url.begin(), url.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      c == '-' || c == '.' || c == '_' || c == '~' || c == '/' || c == ':';
           });
}

// NOLINTBEGIN(readability-magic-numbers): ISO 8601 field widths and ranges
std::optional<int> Digits(std::string_view text, std::size_t at, std::size_t count) {
    if (at + count > text.size()) return std::nullopt;
    int value = 0;
    for (std::size_t i = at; i < at + count; ++i) {
        if (std::isdigit(static_cast<unsigned char>(text[i])) == 0) return std::nullopt;
        value = value * 10 + (text[i] - '0');
    }
    return value;
}

// An ISO 8601 timestamp: "YYYY-MM-DD", optionally followed by "THH:MM[:SS[.f]]"
// and "Z" or "+HH[:]MM"/"-HH[:]MM"; no zone is UTC. nullopt for anything else.
// In whole seconds on purpose: system_clock's own duration is nanoseconds on
// libstdc++, whose int64 range ends in 2262 -- a far expiry (2999) converted
// to it wrapped negative and read as long expired on Linux only.
std::optional<std::chrono::sys_seconds> ParseTimestamp(std::string_view text) {
    const auto year = Digits(text, 0, 4);
    const auto month = Digits(text, 5, 2);
    const auto day = Digits(text, 8, 2);
    if (!year || !month || !day || text[4] != '-' || text[7] != '-') return std::nullopt;
    const std::chrono::year_month_day date{std::chrono::year(*year),
                                           std::chrono::month(static_cast<unsigned>(*month)),
                                           std::chrono::day(static_cast<unsigned>(*day))};
    if (!date.ok()) return std::nullopt;
    std::chrono::seconds offset{0};  // the time of day, less the zone's offset
    std::size_t at = 10;
    if (at < text.size() && (text[at] == 'T' || text[at] == ' ')) {
        const auto hour = Digits(text, at + 1, 2);
        const auto minute = Digits(text, at + 4, 2);
        if (!hour || !minute || text[at + 3] != ':' || *hour > 23 || *minute > 59) {
            return std::nullopt;
        }
        offset += std::chrono::hours(*hour) + std::chrono::minutes(*minute);
        at += 6;
        if (at < text.size() && text[at] == ':') {
            const auto second = Digits(text, at + 1, 2);
            if (!second || *second > 60) return std::nullopt;
            offset += std::chrono::seconds(*second);
            at += 3;
            if (at < text.size() && text[at] == '.') {
                ++at;
                const std::size_t start = at;
                while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at])) != 0) {
                    ++at;
                }
                if (at == start) return std::nullopt;
            }
        }
        if (at < text.size() && (text[at] == 'Z' || text[at] == 'z')) {
            ++at;
        } else if (at < text.size() && (text[at] == '+' || text[at] == '-')) {
            const bool ahead = text[at] == '+';
            const auto zone_hour = Digits(text, at + 1, 2);
            std::size_t minute_at = at + 3;
            if (minute_at < text.size() && text[minute_at] == ':') ++minute_at;
            const auto zone_minute = Digits(text, minute_at, 2);
            // Out of range is no offset: read as one, it would move the
            // instant by days.
            if (!zone_hour || !zone_minute || *zone_hour > 23 || *zone_minute > 59) {
                return std::nullopt;
            }
            const auto zone = std::chrono::hours(*zone_hour) + std::chrono::minutes(*zone_minute);
            offset -= ahead ? zone : -zone;
            at = minute_at + 2;
        }
    }
    if (at != text.size()) return std::nullopt;
    return std::chrono::sys_days(date) + offset;
}
// NOLINTEND(readability-magic-numbers)

class BraveImporter : public config::SecretImporter {
public:
    std::string_view Type() const override { return kImporterType; }

    bool Detect(const nlohmann::json& document) const override {
        const std::string* key = StringAt(document, "key");
        const std::string* header = StringAt(document, "header");
        const std::string* base_url = StringAt(document, "base_url");
        return key != nullptr && !key->empty() && header != nullptr && *header == kHeader &&
               base_url != nullptr && OnApiHost(*base_url);
    }

    // Validated on its own: --type skips Detect. No message quotes the key.
    ImportedSecret Import(const nlohmann::json& document) const override {
        if (!document.is_object()) {
            throw SecretImportError("not a Brave key file: expected a JSON object");
        }
        const std::string* key = StringAt(document, "key");
        if (key == nullptr || key->empty()) {
            throw SecretImportError("no key: \"key\" must be a non-empty string");
        }
        // Refused here, not at the first search: imported, it would replace
        // a working `brave` secret with one no request can carry.
        if (!HeaderSafeKey(*key)) {
            throw SecretImportError(
                "\"key\" holds whitespace or a control character: not a key the API takes");
        }
        // Absent is fine (the API takes only the one); present, it must say so.
        if (const auto header = document.find("header");
            header != document.end() && !(header->is_string() && *header == kHeader)) {
            throw SecretImportError(
                "\"header\" is not X-Subscription-Token: not a Brave Search API key");
        }
        const std::string* base_url = StringAt(document, "base_url");
        if (base_url == nullptr || !PlainHttpsUrl(*base_url)) {
            throw SecretImportError("\"base_url\" must be a plain https:// URL (" +
                                    std::string(kHttps) + std::string(kApiHost) + "/res/v1)");
        }
        std::string base = *base_url;
        while (!base.empty() && base.back() == '/') base.pop_back();
        // The key is bound to this host, and the next steps point web_search
        // at it: a file naming any other would send the key there.
        if (!OnApiHost(base)) {
            throw SecretImportError("\"base_url\" is not on " + std::string(kApiHost) +
                                    ": not a Brave Search API key file");
        }

        ImportedSecret secret;
        secret.name = kSecretName;
        secret.value = *key;
        secret.hosts = {std::string(kApiHost)};

        const auto expires = document.find("expires_at");
        if (expires != document.end() && !expires->is_null()) {
            const auto when = expires->is_string()
                                  ? ParseTimestamp(expires->get_ref<const std::string&>())
                                  : std::nullopt;
            if (when && *when <= std::chrono::floor<std::chrono::seconds>(
                                     std::chrono::system_clock::now())) {
                // A parsed timestamp is date-shaped by construction: safe to show.
                throw SecretImportError("this key expired at " +
                                        expires->get_ref<const std::string&>() +
                                        "; create a new one in the Brave Search API dashboard");
            }
            if (!when) {
                secret.next_steps.push_back(
                    "(\"expires_at\" could not be read; the dashboard shows when the key expires)");
            }
        }

        const std::string ref = std::string("secret:") + kSecretName;
        secret.next_steps.push_back("To search with it, select the brave backend in tools-web:");
        secret.next_steps.push_back("  minimal plugin set tools-web search.backend " +
                                    std::string(kImporterType));
        secret.next_steps.push_back("  minimal plugin set tools-web search.api_url " + base +
                                    std::string(kWebSearchPath));
        secret.next_steps.push_back("  minimal plugin set tools-web search.api_key " + ref);
        secret.next_steps.push_back(
            "Then delete the downloaded key file: the key is stored now, and the file holds it "
            "in plain text.");
        return secret;
    }
};

}  // namespace

std::unique_ptr<config::SecretImporter> MakeBraveImporter() {
    return std::make_unique<BraveImporter>();
}

}  // namespace minimal::search_brave
