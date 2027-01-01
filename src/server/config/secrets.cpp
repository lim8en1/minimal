#include "minimal/config/secrets.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/config_paths.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/env.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/policy.hpp"

namespace minimal::config {
namespace {

constexpr std::string_view kEnvPrefix = "env:";
constexpr std::string_view kSecretPrefix = "secret:";

std::string ToLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

struct HostPort {
    std::string host;  // lowercased, IPv6 brackets removed
    std::string port;  // "" when neither named nor implied by the scheme
};

// An IPv6 address's characters: hex digits, ':' and '.' (an embedded v4
// tail). A shape check, not a parser: enough that "a:b:host" is no address.
bool IsIpv6Text(std::string_view text) {
    return text.find(':') != std::string_view::npos &&
           std::all_of(text.begin(), text.end(), [](unsigned char c) {
               return std::isxdigit(c) != 0 || c == ':' || c == '.';
           });
}

bool IsPort(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return std::isdigit(c) != 0;
    });
}

// "[::1]:8080", "host:443", "host", "::1" (bare IPv6: no port). nullopt for
// anything else -- an empty host, an unclosed bracket, text after one, a
// colon with no port or a port that is not a number: as an allowed host, a
// malformed spec must match nothing, never every port.
std::optional<HostPort> ParseHostSpec(const std::string& spec) {
    if (!spec.empty() && spec.front() == '[') {
        const auto close = spec.find(']');
        if (close == std::string::npos ||
            !IsIpv6Text(std::string_view(spec).substr(1, close - 1))) {
            return std::nullopt;
        }
        HostPort out{ToLower(spec.substr(1, close - 1)), ""};
        const std::string_view rest = std::string_view(spec).substr(close + 1);
        if (rest.empty()) return out;
        if (rest.front() != ':' || !IsPort(rest.substr(1))) return std::nullopt;
        out.port = std::string(rest.substr(1));
        return out;
    }
    const auto colon = spec.find(':');
    if (colon == std::string::npos) {
        if (spec.empty()) return std::nullopt;
        return HostPort{ToLower(spec), ""};
    }
    if (spec.find(':', colon + 1) != std::string::npos) {  // a bare IPv6 address
        if (!IsIpv6Text(spec)) return std::nullopt;
        return HostPort{ToLower(spec), ""};
    }
    if (colon == 0 || !IsPort(std::string_view(spec).substr(colon + 1))) return std::nullopt;
    return HostPort{ToLower(spec.substr(0, colon)), spec.substr(colon + 1)};
}

// The destination's host and port; the port defaults from an http(s) scheme.
std::optional<HostPort> ParseUrlHost(const std::string& url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return std::nullopt;
    const std::string scheme = ToLower(url.substr(0, scheme_end));
    std::string authority = url.substr(scheme_end + 3);
    authority = authority.substr(0, authority.find_first_of("/?#"));
    if (const auto at = authority.rfind('@'); at != std::string::npos) {
        authority = authority.substr(at + 1);
    }
    auto parsed = ParseHostSpec(authority);
    if (!parsed) return std::nullopt;
    HostPort out = std::move(*parsed);
    if (out.port.empty()) {
        if (scheme == "https") out.port = "443";
        if (scheme == "http") out.port = "80";
    }
    return out;
}

std::string DescribeHost(const std::string& url) {
    const auto parsed = ParseUrlHost(url);
    if (!parsed) return url.empty() ? "an unchecked destination" : "'" + url + "'";
    return parsed->host + (parsed->port.empty() ? "" : ":" + parsed->port);
}

std::optional<SecretEntry> ReadStoreEntry(const std::filesystem::path& path,
                                          const std::string& name) {
    const common::ReadFileResult file = common::ReadFile(path);
    if (file.status == common::ReadFileResult::Status::kNotFound) return std::nullopt;
    if (!file.ok()) throw std::runtime_error(file.error);
    for (auto& [key, entry] : ParseSecretStore(file.contents)) {
        if (key == name) return std::move(entry);
    }
    return std::nullopt;
}

}  // namespace

std::string QuotedForMessage(std::string_view value) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char c : value) {
        if (out.size() >= kMaxQuotedConfigValueBytes) {
            out += "...";
            break;
        }
        // NOLINTNEXTLINE(readability-magic-numbers) -- printable ASCII
        if (c >= 0x20 && c < 0x7f) {
            out += static_cast<char>(c);
        } else {
            out += "\\x";
            out += kHex[c >> 4];   // NOLINT(readability-magic-numbers) -- a nibble
            out += kHex[c & 0xf];  // NOLINT(readability-magic-numbers) -- a nibble
        }
    }
    return out;
}

std::filesystem::path SecretStorePath() { return common::DataDir() / "secrets.json"; }

std::vector<std::pair<std::string, SecretEntry>> ParseSecretStore(const std::string& contents) {
    std::vector<std::pair<std::string, SecretEntry>> out;
    if (contents.empty()) return out;
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(contents);
    } catch (const nlohmann::json::parse_error& error) {
        // Where, never what: the parser's own message quotes the text it
        // last read -- here, possibly part of a secret value, headed for a
        // log or a terminal.
        throw ConfigError("secrets.json: invalid JSON at byte " + std::to_string(error.byte));
    } catch (const std::exception&) {
        throw ConfigError("secrets.json: invalid JSON");
    }
    // Strict: an entry that is not {"value": "...", "hosts": [...]} is an
    // error, never skipped -- a skipped entry reads as "not set", and a
    // skipped `hosts` would let a host-bound key go anywhere. Every shape
    // error names a type, never a value: Reader's own messages quote what
    // they found, which here may be a secret (a numeric key, a value pasted
    // into `hosts`, the whole file as one string).
    const auto type_of = [](const nlohmann::json& value) {
        return std::string(value.is_string() ? "a string" : value.type_name());
    };
    if (!doc.is_object()) {
        throw ConfigError("secrets.json: the top level must be an object, got " + type_of(doc));
    }
    Reader root(doc, "secrets.json");
    for (const auto& [name, node] : doc.items()) {
        if (IsCommentKey(name)) continue;
        root.Accept(name);
        if (!node.is_object()) {
            root.Fail(name, "must be an object {\"value\": \"...\", \"hosts\": [...]}, got " +
                                std::string(node.is_string() ? "a bare string" : node.type_name()));
        }
        if (const auto value = node.find("value"); value != node.end() && !value->is_string()) {
            root.Fail(name + ".value", "must be a string, got " + type_of(*value));
        }
        if (const auto hosts = node.find("hosts"); hosts != node.end()) {
            if (!hosts->is_array()) {
                root.Fail(name + ".hosts", "must be a list of strings, got " + type_of(*hosts));
            }
            for (const auto& host : *hosts) {
                if (!host.is_string()) {
                    root.Fail(name + ".hosts", "must contain only strings, got " + type_of(host));
                }
            }
        }
        Reader entry_reader = root.Child(node, name);
        SecretEntry entry;
        entry.value = entry_reader.RequireString("value");
        entry.hosts = entry_reader.StringList("hosts");
        for (const auto& host : entry.hosts) {
            if (!ValidHostSpec(host)) {
                entry_reader.Fail("hosts", "'" + QuotedForMessage(host) + "' is not host, host:port, an IPv6 address (bare or [v6]) or [v6]:port");
            }
        }
        entry_reader.Finish();
        out.emplace_back(name, std::move(entry));
    }
    return out;
}

bool ValidHostSpec(const std::string& spec) {
    return spec.find_first_of("/@?#") == std::string::npos &&
           std::none_of(spec.begin(), spec.end(),
                        [](unsigned char c) { return std::isspace(c) != 0 || std::iscntrl(c) != 0; }) &&
           ParseHostSpec(spec).has_value();
}

bool HostAllowed(const std::vector<std::string>& hosts, const std::string& url) {
    if (hosts.empty()) return true;
    const auto destination = ParseUrlHost(url);
    if (!destination) return false;
    return std::any_of(hosts.begin(), hosts.end(), [&](const std::string& spec) {
        const auto allowed = ParseHostSpec(spec);
        return allowed && allowed->host == destination->host &&
               (allowed->port.empty() || allowed->port == destination->port);
    });
}

SecretResolver::SecretResolver(std::filesystem::path store_path)
    : store_path_(std::move(store_path)) {}

common::SecretHandle SecretResolver::Bind(const std::string& ref,
                                          const std::string& destination_url) const {
    if (ref.empty()) return {};

    if (ref.rfind(kEnvPrefix, 0) == 0) {
        const std::string name = ref.substr(kEnvPrefix.size());
        if (name.empty()) {
            throw std::runtime_error("'" + QuotedForMessage(ref) +
                                     "' names no environment variable");
        }
        // Read once, here. Unset is not a load error: requests through this
        // reference fail naming the variable, and nothing else is affected.
        const auto value = common::LookupEnv(name);
        if (!value) {
            const std::string message =
                "'" + QuotedForMessage(ref) + "' names an environment variable that is unset";
            return common::SecretHandle(ref, "env " + name, [message]() -> common::SecretValue {
                throw std::runtime_error(message);
            });
        }
        common::SecretValue fixed{*value, "env " + name};
        return common::SecretHandle(ref, "env " + name, [fixed] { return fixed; });
    }

    if (ref.rfind(kSecretPrefix, 0) != 0) {
        // "word:..." reads as a reference, not a key: a typo'd scheme
        // ("secrets:openai") would otherwise go out verbatim as the key and
        // come back as a 401. A real key shaped like that is stored with
        // /secret set and named as secret:NAME.
        const auto colon = ref.find(':');
        if (colon != std::string::npos && colon > 0 &&
            std::all_of(ref.begin(), ref.begin() + static_cast<std::ptrdiff_t>(colon),
                        [](unsigned char c) { return std::isalpha(c) != 0; })) {
            // The scheme only, never the whole value: it may be a real key.
            throw std::runtime_error("unknown key reference scheme '" + ref.substr(0, colon) +
                                     ":' (expected env:NAME or secret:NAME; store a literal of "
                                     "this shape with /secret set)");
        }
        return common::SecretHandle::Literal(ref);
    }

    const std::string name = ref.substr(kSecretPrefix.size());
    if (name.empty()) {
        throw std::runtime_error("'" + QuotedForMessage(ref) +
                                 "' names no secret: expected secret:NAME");
    }
    // A stored name never holds ':' (/secret set refuses one). The form
    // "secret:<plugin>:NAME" once named a plugin's secret source; there are
    // none, and the store is the one place secrets live.
    if (name.find(':') != std::string::npos) {
        throw std::runtime_error("'" + QuotedForMessage(ref) +
                                 "' is not a secret reference: expected secret:NAME, "
                                 "a name without ':' stored with /secret set");
    }

    auto get = [store_path = store_path_ ? *store_path_ : SecretStorePath(), name, ref,
                destination_url]() -> common::SecretValue {
        std::optional<SecretEntry> entry = ReadStoreEntry(store_path, name);
        if (!entry) {
            const std::string shown = QuotedForMessage(name);
            // The command only when the shown name is the name: an escaped
            // or shortened one would name a different key.
            // A space would split the name into the command's arguments.
            const bool typeable = shown == name && name.find(' ') == std::string::npos;
            throw std::runtime_error("secret '" + shown + "' is not set (" +
                                     (typeable ? "/secret set " + shown + " <value>"
                                               : std::string("set it with /secret set")) +
                                     ")");
        }
        // No empty value to refuse here: ParseSecretStore refuses the store.
        if (!HostAllowed(entry->hosts, destination_url)) {
            std::string bound;
            for (const auto& host : entry->hosts) bound += (bound.empty() ? "" : ", ") + host;
            throw std::runtime_error("'" + QuotedForMessage(ref) + "' is bound to hosts [" + bound +
                                     "] and may not be sent to " +
                                     QuotedForMessage(DescribeHost(destination_url)));
        }
        return {std::move(entry->value), store_path.string()};
    };
    return common::SecretHandle(ref, ref, std::move(get));
}

}  // namespace minimal::config
