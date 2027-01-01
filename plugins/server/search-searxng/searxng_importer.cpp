#include "searxng_importer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <optional>
#include <system_error>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace minimal::search_searxng {
namespace {

using config::ImportedSecret;
using config::SecretImportError;

constexpr const char* kUrlKey = "SEARXNG_URL";
constexpr const char* kUserKey = "SEARXNG_USER";
constexpr const char* kPasswordKey = "SEARXNG_PASSWORD";
constexpr const char* kTokenKey = "SEARXNG_TOKEN";
constexpr const char* kSecretName = "searxng";
constexpr std::string_view kHttp = "http://";
constexpr std::string_view kHttps = "https://";
// SearXNG's search endpoint, and the parameter that makes it answer JSON:
// it picks the output by `format`, not by the Accept header the backend sends.
constexpr std::string_view kSearchPath = "/search";
constexpr std::string_view kJsonFormat = "?format=json";
constexpr unsigned kMaxPort = 65535;  // NOLINT(readability-magic-numbers): RFC 793

// Name suffixes that resolve only inside a private network: RFC 6761's
// localhost, RFC 6762's mDNS .local, RFC 8375's .home.arpa, and .internal,
// reserved by ICANN (2024) for private use.
constexpr std::array<std::string_view, 4> kPrivateSuffixes = {".localhost", ".local", ".home.arpa",
                                                              ".internal"};

const std::string* StringAt(const nlohmann::json& document, const char* key) {
    if (!document.is_object()) return nullptr;
    const auto it = document.find(key);
    return it != document.end() && it->is_string() ? it->get_ptr<const std::string*>() : nullptr;
}

bool NonEmpty(const std::string* value) { return value != nullptr && !value->empty(); }

std::string ToLower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool HasControl(const std::string& value) {
    return std::any_of(value.begin(), value.end(),
                       [](unsigned char c) { return std::iscntrl(c) != 0; });
}

// The URL is printed inside shell commands the user copies, and it comes from
// a file: only characters that need no quoting are taken (as search-brave's
// importer does). That also leaves out userinfo ('@'), a query and a fragment.
// ASCII by hand: std::isalnum follows the locale, under which a byte >= 0x80
// may count as a letter.
bool PlainUrlCharacters(std::string_view url) {
    return std::all_of(url.begin(), url.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               c == '-' || c == '.' || c == '_' || c == '~' || c == '/' || c == ':';
    });
}

bool AsciiDigit(char c) { return c >= '0' && c <= '9'; }
bool AsciiHexDigit(char c) { return AsciiDigit(c) || (c >= 'a' && c <= 'f'); }

// Whether `host` (lowercase) is an IPv4 address rather than a name: its last
// label is a number -- decimal digits, or "0x" and hex digits. The WHATWG
// URL standard's test, which curl follows: a resolver reads such a host as
// an address (2130706433, 0x7f.1, 127.1), never as a DNS name.
bool EndsInNumber(std::string_view host) {
    const auto dot = host.rfind('.');
    const std::string_view last = dot == std::string_view::npos ? host : host.substr(dot + 1);
    if (last.empty()) return false;
    if (std::all_of(last.begin(), last.end(), AsciiDigit)) return true;
    return last.starts_with("0x") && std::all_of(last.begin() + 2, last.end(), AsciiHexDigit);
}

// NOLINTBEGIN(readability-magic-numbers): IPv4's bases and bit widths
// One part of a numeric host, in the base its prefix says: "0x" hex, a
// leading 0 octal, else decimal. nullopt for a digit outside the base, an
// empty part ("0x" alone) or more than 32 bits.
std::optional<std::uint32_t> Ipv4Part(std::string_view part) {
    int base = 10;
    if (part.starts_with("0x")) {
        base = 16;
        part.remove_prefix(2);
    } else if (part.size() > 1 && part.front() == '0') {
        base = 8;
        part.remove_prefix(1);
    }
    if (part.empty()) return std::nullopt;
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value, base);
    if (error != std::errc() || end != part.data() + part.size()) return std::nullopt;
    return value;
}

// A numeric host as a resolver reads it (inet_aton(3); the WHATWG URL
// parser, which curl follows): one to four dot-separated parts, each
// decimal, "0x" hex or -- with a leading zero -- octal, the last filling
// the bytes the others leave. So 127.1 and 2130706433 are 127.0.0.1, and
// 010.0.0.1 is 8.0.0.1, not 10.0.0.1. nullopt when it is no valid address.
std::optional<std::array<unsigned, 4>> Ipv4(std::string_view host) {
    std::array<std::uint32_t, 4> parts{};
    std::size_t count = 0;
    while (true) {
        const auto dot = host.find('.');
        if (count == parts.size()) return std::nullopt;  // a fifth part
        const auto part = Ipv4Part(host.substr(0, dot));
        if (!part) return std::nullopt;
        parts[count++] = *part;
        if (dot == std::string_view::npos) break;
        host.remove_prefix(dot + 1);
    }
    std::uint32_t address = 0;
    for (std::size_t i = 0; i + 1 < count; ++i) {
        if (parts[i] > 255) return std::nullopt;
        address |= parts[i] << (24 - 8 * i);
    }
    // The last part fills the bytes left: 32 bits alone, 8 as the fourth.
    const std::uint64_t last_max = (std::uint64_t{1} << (8 * (5 - count))) - 1;
    if (parts[count - 1] > last_max) return std::nullopt;
    address |= parts[count - 1];
    return std::array<unsigned, 4>{address >> 24, (address >> 16) & 0xFF, (address >> 8) & 0xFF,
                                   address & 0xFF};
}
// NOLINTEND(readability-magic-numbers)

// Whether `host` (lowercase, no port) is reachable only from inside: the
// address ranges tools-web's url_policy calls private (loopback, RFC 1918,
// link-local, CGNAT, unspecified), localhost, a reserved private-use suffix,
// or a single-label name (a container's or the LAN's, resolved locally). Read
// from the literal: an import does not resolve names. A host that ends in a
// number is an address (EndsInNumber) and is judged by its range only --
// never as a single-label name.
bool PrivateHost(std::string_view host) {
    if (EndsInNumber(host)) {
        const auto ip = Ipv4(host);
        if (!ip) return false;  // ParseUrl refused it already
        const auto& o = *ip;
        // NOLINTBEGIN(readability-magic-numbers): IANA special-purpose ranges
        return o[0] == 127 || o[0] == 10 || o[0] == 0 || (o[0] == 172 && (o[1] & 0xF0) == 16) ||
               (o[0] == 192 && o[1] == 168) || (o[0] == 169 && o[1] == 254) ||
               (o[0] == 100 && (o[1] & 0xC0) == 64);
        // NOLINTEND(readability-magic-numbers)
    }
    if (host == "localhost" || host.find('.') == std::string_view::npos) return true;
    // The suffix's own apex too: `home.arpa` is as private as `x.home.arpa`.
    return std::any_of(kPrivateSuffixes.begin(), kPrivateSuffixes.end(),
                       [&](std::string_view suffix) {
                           return host.ends_with(suffix) || host == suffix.substr(1);
                       });
}

struct Target {
    std::string base;     // the URL, trailing '/' dropped
    std::string binding;  // host[:port], lowercase
    std::string path;     // base's path after the authority, "" when none
};

// SEARXNG_URL checked and split. The URL is never quoted in a refusal: a
// URL with userinfo carries a password.
Target ParseUrl(const std::string& url) {
    const std::string syntax =
        "\"SEARXNG_URL\" must be a plain http:// or https:// URL with a host, such as "
        "https://searx.example.com";
    const bool https = url.starts_with(kHttps);
    if (!https && !url.starts_with(kHttp)) throw SecretImportError(syntax);
    const std::size_t scheme = (https ? kHttps : kHttp).size();
    // Each refusal says its own reason; all of them are refused by
    // PlainUrlCharacters anyway.
    const std::string_view written = std::string_view(url).substr(scheme);
    const std::string_view authority_written = written.substr(0, written.find_first_of("/?#"));
    if (authority_written.find('@') != std::string_view::npos) {
        throw SecretImportError(
            "\"SEARXNG_URL\" carries user:password@; give them as SEARXNG_USER and "
            "SEARXNG_PASSWORD instead");
    }
    if (authority_written.starts_with("[")) {
        throw SecretImportError(
            "\"SEARXNG_URL\" has an IPv6 address, which the importer does not take; use a "
            "name or an IPv4 address");
    }
    if (!PlainUrlCharacters(url)) {
        throw SecretImportError(syntax + ", without a query, '@' or quoting");
    }
    Target target;
    target.base = url;
    while (target.base.size() > scheme && target.base.back() == '/') target.base.pop_back();
    const std::string_view rest = std::string_view(target.base).substr(scheme);
    const auto path_start = rest.find('/');
    const std::string authority = ToLower(rest.substr(0, path_start));
    if (path_start != std::string_view::npos) target.path = rest.substr(path_start);
    const auto colon = authority.find(':');
    const std::string host = authority.substr(0, colon);
    if (host.empty() || host.front() == '.' || host.back() == '.' ||
        host.find("..") != std::string::npos) {
        throw SecretImportError(syntax);
    }
    // A host ending in a number is an address, as a resolver reads it, or
    // nothing: never a name to be judged by its spelling.
    if (EndsInNumber(host) && !Ipv4(host)) {
        throw SecretImportError("\"SEARXNG_URL\"'s host is numeric but not an IPv4 address");
    }
    if (colon != std::string::npos) {
        const std::string port = authority.substr(colon + 1);
        const bool digits = !port.empty() && port.size() <= 5 &&  // NOLINT(readability-magic-numbers)
                            std::all_of(port.begin(), port.end(), [](unsigned char c) {
                                return std::isdigit(c) != 0;
                            });
        if (!digits || std::stoul(port) == 0 || std::stoul(port) > kMaxPort) {
            throw SecretImportError("\"SEARXNG_URL\" has an invalid port");
        }
    }
    // Cleartext only where the network is the operator's own: elsewhere the
    // password or token would cross the internet readable.
    if (!https && !PrivateHost(host)) {
        throw SecretImportError(
            "\"SEARXNG_URL\" is http:// on a public host: the credentials would be sent in "
            "cleartext; use https:// (http:// is taken for loopback and private hosts only)");
    }
    target.binding = authority;
    return target;
}

class SearxngImporter : public config::SecretImporter {
public:
    std::string_view Type() const override { return kImporterType; }

    bool Detect(const nlohmann::json& document) const override {
        if (!NonEmpty(StringAt(document, kUrlKey))) return false;
        const bool basic = NonEmpty(StringAt(document, kUserKey)) &&
                           NonEmpty(StringAt(document, kPasswordKey));
        return basic || NonEmpty(StringAt(document, kTokenKey));
    }

    // Validated on its own: --type skips Detect. No message quotes a value.
    ImportedSecret Import(const nlohmann::json& document) const override {
        if (!document.is_object()) {
            throw SecretImportError(
                "not a SearXNG credentials file: expected SEARXNG_URL and SEARXNG_USER/"
                "SEARXNG_PASSWORD or SEARXNG_TOKEN");
        }
        const std::string* url = StringAt(document, kUrlKey);
        if (!NonEmpty(url)) {
            throw SecretImportError("no SEARXNG_URL: the instance's address is needed to bind "
                                    "the credentials to it");
        }
        const std::string* user = StringAt(document, kUserKey);
        const std::string* password = StringAt(document, kPasswordKey);
        const std::string* token = StringAt(document, kTokenKey);
        const bool has_basic = NonEmpty(user) || NonEmpty(password);
        const bool has_token = NonEmpty(token);
        if (has_basic && has_token) {
            // Named as set: a user beside a token is not "both pairs".
            const std::string basic_keys = NonEmpty(user) && NonEmpty(password)
                                               ? std::string(kUserKey) + "/" + kPasswordKey
                                               : std::string(NonEmpty(user) ? kUserKey : kPasswordKey);
            throw SecretImportError("both " + basic_keys + " and " + kTokenKey +
                                    " are set: ambiguous; remove the one the instance does not use");
        }
        if (!has_basic && !has_token) {
            throw SecretImportError(
                "no credentials: set SEARXNG_USER and SEARXNG_PASSWORD (basic auth) or "
                "SEARXNG_TOKEN (bearer); a SearXNG without auth needs no secret, only "
                "search.api_url");
        }
        if (has_basic && !(NonEmpty(user) && NonEmpty(password))) {
            throw SecretImportError(
                "basic auth needs both SEARXNG_USER and SEARXNG_PASSWORD, non-empty");
        }
        // Basic auth's user:password has one colon that separates: a user
        // with its own would be split there by the proxy.
        if (has_basic && user->find(':') != std::string::npos) {
            throw SecretImportError("SEARXNG_USER contains ':', which HTTP basic auth cannot carry");
        }
        // A control byte (a newline from a quoted "\n") in a header value
        // would end the header or the request.
        if (has_basic ? HasControl(*user) || HasControl(*password) : HasControl(*token)) {
            throw SecretImportError(std::string(has_basic ? "SEARXNG_USER or SEARXNG_PASSWORD"
                                                          : "SEARXNG_TOKEN") +
                                    " contains a control character");
        }
        // A bearer token goes into the header bare, so the backend refuses
        // one with a space in it on every search: refused here instead. (Basic
        // auth's user:password is base64-encoded: a space is fine there.)
        if (!has_basic && token->find_first_of(" \t") != std::string::npos) {
            throw SecretImportError("SEARXNG_TOKEN contains whitespace");
        }
        const Target target = ParseUrl(*url);

        ImportedSecret secret;
        secret.name = kSecretName;
        secret.value = has_basic ? *user + ":" + *password : *token;
        secret.hosts = {target.binding};

        std::string api_url = target.base;
        // The path's, not the URL's, ending: `https://search` has no path.
        if (!target.path.ends_with(kSearchPath)) api_url += kSearchPath;
        api_url += kJsonFormat;
        const std::string set = "  minimal plugin set tools-web ";
        secret.next_steps = {
            "To search with it, select the searxng backend in tools-web:",
            set + "search.backend " + kImporterType,
            // Quoted for the shell: '?' is a glob character. The URL has no
            // quote of its own (PlainUrlCharacters).
            set + "search.api_url '" + api_url + "'",
            set + "search.options '{\"auth\":\"" + (has_basic ? "basic" : "bearer") + "\"}'",
            set + "search.api_key secret:" + kSecretName,
            "SearXNG answers JSON only when its settings.yml lists it: search: formats: [html, "
            "json] (without it every search is a 403).",
            "Then delete the credentials file, or keep it private (chmod 600): the credentials "
            "are stored now, and the file holds them in plain text."};
        return secret;
    }
};

}  // namespace

std::unique_ptr<config::SecretImporter> MakeSearxngImporter() {
    return std::make_unique<SearxngImporter>();
}

}  // namespace minimal::search_searxng
