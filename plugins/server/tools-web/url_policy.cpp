#include "url_policy.hpp"

#include "minimal/net/http_client.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace minimal::tools_web {

namespace {

// NOLINTBEGIN(readability-magic-numbers) -- the IANA special-purpose address
// registries (RFC 6890 and the RFCs cited per range): prefixes and masks.
bool IsPrivateOrLocalIPv4(const in_addr& addr) {
    const std::uint32_t ip = ntohl(addr.s_addr);
    if ((ip & 0xFF000000u) == 0x7F000000u) return true;  // 127.0.0.0/8 loopback
    if ((ip & 0xFF000000u) == 0x0A000000u) return true;  // 10.0.0.0/8
    if ((ip & 0xFFF00000u) == 0xAC100000u) return true;  // 172.16.0.0/12
    if ((ip & 0xFFFF0000u) == 0xC0A80000u) return true;  // 192.168.0.0/16
    // 169.254.0.0/16 link-local -- includes the cloud-metadata address
    // 169.254.169.254, the single most common SSRF target in practice.
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) return true;
    // 100.64.0.0/10 CGNAT / shared address space (RFC 6598) -- carrier and
    // cloud internal networks route on it; a fetch to it targets
    // infrastructure the user was never meant to reach.
    if ((ip & 0xFFC00000u) == 0x64400000u) return true;
    // 192.0.0.0/24 (RFC 7335) -- IETF protocol assignments; the not-locally-
    // connected address an attacker can name to probe special-purpose
    // infrastructure, and nowhere near a legitimate fetch target.
    if ((ip & 0xFFFFFF00u) == 0xC0000000u) return true;
    if ((ip & 0xFF000000u) == 0x00000000u) return true;  // 0.0.0.0/8 "this network"
    // 198.18.0.0/15 (RFC 2544) -- benchmarking space that internal test
    // networks and some VPN/fake-IP setups route on regardless.
    if ((ip & 0xFFFE0000u) == 0xC6120000u) return true;
    if ((ip & 0xF0000000u) == 0xE0000000u) return true;  // 224.0.0.0/4 multicast
    // 240.0.0.0/4 (RFC 1112) reserved -- also covers 255.255.255.255, the
    // limited broadcast address, as its top subnet.
    if ((ip & 0xF0000000u) == 0xF0000000u) return true;
    return false;
}

bool IsPrivateOrLocalIPv6(const in6_addr& addr) {
    if (IN6_IS_ADDR_LOOPBACK(&addr)) return true;
    if (IN6_IS_ADDR_LINKLOCAL(&addr)) return true;
    if (IN6_IS_ADDR_SITELOCAL(&addr)) return true;  // deprecated, still worth refusing
    if (IN6_IS_ADDR_UNSPECIFIED(&addr)) return true;
    if (IN6_IS_ADDR_V4MAPPED(&addr)) {
        in_addr v4{};
        std::memcpy(&v4, &addr.s6_addr[12], sizeof(v4));
        return IsPrivateOrLocalIPv4(v4);
    }
    if ((addr.s6_addr[0] & 0xFE) == 0xFC) return true;  // fc00::/7 unique local
    // 64:ff9b::/96 -- the well-known NAT64 prefix (RFC 6052): the last 32
    // bits are an embedded IPv4 address a NAT64 gateway translates
    // literally, so a public-looking v6 literal can smuggle a private v4
    // target past a v4-only denylist.
    if (addr.s6_addr[0] == 0x00 && addr.s6_addr[1] == 0x64 && addr.s6_addr[2] == 0xff &&
        addr.s6_addr[3] == 0x9b &&
        std::all_of(addr.s6_addr + 4, addr.s6_addr + 12,
                    [](std::uint8_t b) { return b == 0; })) {
        return true;
    }
    // 64:ff9b:1::/48 (RFC 8215) -- the local-use NAT64 prefix: the same
    // embedded-IPv4 shape as the well-known one, for a site's own gateway.
    if (addr.s6_addr[0] == 0x00 && addr.s6_addr[1] == 0x64 && addr.s6_addr[2] == 0xff &&
        addr.s6_addr[3] == 0x9b && addr.s6_addr[4] == 0x00 && addr.s6_addr[5] == 0x01) {
        return true;
    }
    // ::/96, IPv4-compatible (deprecated, RFC 4291) -- `::127.0.0.1` -- and
    // ::ffff:0:0:0/96, IPv4-translated (RFC 2765): both embed an IPv4
    // address a translator or a dual stack reaches literally. Neither is a
    // public destination, so the whole of each is refused.
    const bool zero_head = std::all_of(addr.s6_addr, addr.s6_addr + 8,
                                       [](std::uint8_t b) { return b == 0; });
    if (zero_head && std::all_of(addr.s6_addr + 8, addr.s6_addr + 12,
                                 [](std::uint8_t b) { return b == 0; })) {
        return true;
    }
    if (zero_head && addr.s6_addr[8] == 0xff && addr.s6_addr[9] == 0xff &&
        addr.s6_addr[10] == 0x00 && addr.s6_addr[11] == 0x00) {
        return true;
    }
    // 2001::/32 Teredo (RFC 4380) -- the client's IPv4 address rides in the
    // low bits, obfuscated, through a relay: refused whole, like 6to4.
    if (addr.s6_addr[0] == 0x20 && addr.s6_addr[1] == 0x01 && addr.s6_addr[2] == 0x00 &&
        addr.s6_addr[3] == 0x00) {
        return true;
    }
    if (addr.s6_addr[0] == 0xFF) return true;  // ff00::/8 multicast
    // 2002::/16 (RFC 3056) 6to4 -- the next 32 bits embed an IPv4 address
    // literally, the same smuggling shape as the NAT64 prefix above.
    if (addr.s6_addr[0] == 0x20 && addr.s6_addr[1] == 0x02) return true;
    return false;
}

// NOLINTEND(readability-magic-numbers)

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string port;  // explicit ":port" digits, empty when the URL has none
    bool trailing_dot = false;  // written `example.com.`; `host` has it dropped
};

// Deliberately minimal: enough to split scheme/host/port out of a URL the
// tool itself only ever forwards verbatim to HttpClient (which does its own,
// complete parsing). Not a general-purpose URL parser.
std::optional<ParsedUrl> ParseUrl(const std::string& url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return std::nullopt;
    ParsedUrl parsed;
    parsed.scheme = url.substr(0, scheme_end);

    std::string rest = url.substr(scheme_end + 3);
    // Strip userinfo ("user:pass@host") before the host, if present. The
    // authority ends at the first of '/', '?' or '#' -- matching only up to
    // '/' let an '@' planted in the query or fragment
    // ("http://127.0.0.1?@example.com/") be read as userinfo here, vetting
    // "example.com" while libcurl (which ends the authority the same way)
    // connects to 127.0.0.1: the policy and the transport disagreeing about
    // which host a URL names is exactly the SSRF bypass this function exists
    // to prevent.
    const auto authority_end = rest.find_first_of("/?#");
    const std::string_view authority = std::string_view(rest).substr(0, authority_end);
    if (const auto at = authority.find('@'); at != std::string_view::npos) {
        // Two '@' in the authority: parsers split it at the first or the
        // last, so which host the URL names depends on who reads it. Refused
        // rather than guessed (a valid userinfo percent-encodes its '@').
        if (authority.find('@', at + 1) != std::string_view::npos) return std::nullopt;
        rest = rest.substr(at + 1);
    }

    if (!rest.empty() && rest.front() == '[') {  // IPv6 literal, e.g. [::1]:8080
        const auto close = rest.find(']');
        if (close == std::string::npos) return std::nullopt;
        parsed.host = rest.substr(1, close - 1);
        if (close + 1 < rest.size() && rest[close + 1] == ':') {
            const auto port_end = rest.find_first_of("/?#", close + 2);
            parsed.port = rest.substr(close + 2, port_end - (close + 2));
        }
    } else {
        const auto host_end = rest.find_first_of(":/?#");
        parsed.host = rest.substr(0, host_end);
        if (host_end != std::string::npos && rest[host_end] == ':') {
            const auto port_end = rest.find_first_of("/?#", host_end + 1);
            parsed.port = rest.substr(host_end + 1, port_end - (host_end + 1));
        }
    }
    // The FQDN spelling `example.com.` names the same host: without the dot,
    // so a host rule written `example.com` or `*.example.com` judges it too.
    // (An IPv6 literal never ends in one.)
    if (!parsed.host.empty() && parsed.host.back() == '.' && parsed.host.find(':') == std::string::npos) {
        parsed.host.pop_back();
        parsed.trailing_dot = true;
    }
    // `example.com..` names no host; left with a dot, it would slip past the
    // rule for `example.com`.
    if (parsed.host.empty() || parsed.host.back() == '.') return std::nullopt;
    return parsed;
}

std::string ToLower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// A URI reference split into its five RFC 3986 components (appendix B).
// Resolution tells an absent component (no "//", '?', '#' or scheme) from an
// empty one, hence the flags. (Plain flags, not optionals: GCC 13 at -O2
// misreads a copied optional<string> as maybe-uninitialized.)
struct UriParts {
    std::string scheme, authority, path, query, fragment;
    bool has_scheme = false, has_authority = false, has_query = false, has_fragment = false;
};

UriParts SplitUri(std::string_view text) {
    UriParts parts;
    if (const auto hash = text.find('#'); hash != std::string_view::npos) {
        parts.has_fragment = true;
        parts.fragment = text.substr(hash + 1);
        text = text.substr(0, hash);
    }
    if (const auto question = text.find('?'); question != std::string_view::npos) {
        parts.has_query = true;
        parts.query = text.substr(question + 1);
        text = text.substr(0, question);
    }
    // A scheme is ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) before the
    // first ':' ("a/b:c" is a path: the '/' ends the candidate).
    const auto colon = text.find(':');
    const auto is_scheme_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.';
    };
    if (colon != std::string_view::npos && colon > 0 &&
        std::isalpha(static_cast<unsigned char>(text.front())) != 0 &&
        std::all_of(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(colon), is_scheme_char)) {
        parts.has_scheme = true;
        parts.scheme = text.substr(0, colon);
        text = text.substr(colon + 1);
    }
    if (text.starts_with("//")) {
        text = text.substr(2);
        const auto slash = text.find('/');
        parts.has_authority = true;
        parts.authority = text.substr(0, slash);
        text = slash == std::string_view::npos ? std::string_view{} : text.substr(slash);
    }
    parts.path = text;
    return parts;
}

// RFC 3986 section 5.2.4: "/a/b/../c/./d" -> "/a/c/d".
std::string RemoveDotSegments(std::string_view input) {
    std::string output;
    const auto drop_last_segment = [&output] {
        const auto slash = output.rfind('/');
        output.erase(slash == std::string::npos ? 0 : slash);
    };
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.remove_prefix(3);
        } else if (input.starts_with("./")) {
            input.remove_prefix(2);
        } else if (input.starts_with("/./")) {
            input.remove_prefix(2);
        } else if (input == "/.") {
            input = "/";
        } else if (input.starts_with("/../")) {
            input.remove_prefix(3);
            drop_last_segment();
        } else if (input == "/..") {
            input = "/";
            drop_last_segment();
        } else if (input == "." || input == "..") {
            input = {};
        } else {
            const auto next = input.find('/', 1);
            output += input.substr(0, next);
            input = next == std::string_view::npos ? std::string_view{} : input.substr(next);
        }
    }
    return output;
}

}  // namespace

std::optional<std::string> ResolveReference(const std::string& base, const std::string& reference) {
    const UriParts from = SplitUri(base);
    if (!from.has_scheme || !from.has_authority) return std::nullopt;
    const UriParts ref = SplitUri(reference);

    // Section 5.2.2, the strict form: a reference with a scheme is absolute.
    // Only the base's own path keeps its dot segments.
    UriParts target = ref;
    target.path = RemoveDotSegments(ref.path);
    if (!ref.has_scheme) {
        target.has_scheme = true;
        target.scheme = from.scheme;
        if (!ref.has_authority) {
            target.has_authority = true;
            target.authority = from.authority;
            if (ref.path.empty()) {
                target.path = from.path;
                if (!ref.has_query) {
                    target.has_query = from.has_query;
                    target.query = from.query;
                }
            } else if (ref.path.front() != '/') {
                // Section 5.2.3: a relative path replaces the base's last
                // segment; a base with an authority and no path has "/".
                const auto slash = from.path.rfind('/');
                target.path = RemoveDotSegments(slash == std::string::npos
                                                    ? "/" + ref.path
                                                    : from.path.substr(0, slash + 1) + ref.path);
            }
        }
    }

    // Section 5.3, recomposition. A path starting "//" with no authority
    // ("http:/..//x") would read back as one: no target rather than a host
    // the reference never named.
    if (!target.has_authority && target.path.starts_with("//")) return std::nullopt;
    std::string out = target.scheme + ":";
    if (target.has_authority) out += "//" + target.authority;
    out += target.path;
    if (target.has_query) out += "?" + target.query;
    if (target.has_fragment) out += "#" + target.fragment;
    return out;
}

std::optional<std::string> HostOf(const std::string& url) {
    const auto parsed = ParseUrl(url);
    if (!parsed) return std::nullopt;
    return ToLower(parsed->host);
}

std::optional<std::string> OriginOf(const std::string& url) {
    const auto parsed = ParseUrl(url);
    if (!parsed) return std::nullopt;
    const std::string scheme = ToLower(parsed->scheme);
    std::string port = parsed->port;
    if (port.empty()) {
        if (scheme == "https") port = "443";
        else if (scheme == "http") port = "80";
    }
    return scheme + "://" + ToLower(parsed->host) + ":" + port;
}

UrlCheck CheckUrl(const std::string& url, bool allow_private_hosts) {
    const auto parsed = ParseUrl(url);
    if (!parsed) return UrlCheck{false, "could not parse a host from the URL", ""};

    const std::string scheme = ToLower(parsed->scheme);
    if (scheme != "http" && scheme != "https") {
        return UrlCheck{false, "unsupported scheme '" + parsed->scheme + "' (only http/https)",
                        parsed->host};
    }

    // Refused whatever allow_private_hosts says. The pin below is keyed by
    // the host as written, while an IDN-capable libcurl looks up the name's
    // punycode (ACE) form: a non-ASCII host would miss its own entry and
    // connect re-resolved, unpinned -- the rebinding window the pin exists
    // to close. And host rules are ASCII only, so a Unicode spelling would
    // slip past an `xn--` one. Refused rather than converted: the ASCII
    // `xn--` spelling names the same host and pins as written.
    for (const char c : parsed->host) {
        if (!isascii(static_cast<unsigned char>(c))) {
            return UrlCheck{false,
                            "non-ASCII host names are not supported; use the host's ASCII "
                            "(xn--) form",
                            parsed->host};
        }
    }

    // Through a proxy the PROXY resolves the name: nothing here can see or
    // pin the address it connects to. A host written as an address is still
    // judged (AI_NUMERICHOST: no lookup); a name passes unresolved.
    const std::string proxy = net::EnvironmentProxyFor(scheme, ToLower(parsed->host));
    const auto proxied = [&] {
        UrlCheck out{true, "", parsed->host};
        out.proxy = proxy;
        return out;
    };
    if (allow_private_hosts) return proxied();

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (!proxy.empty()) hints.ai_flags = AI_NUMERICHOST;
    addrinfo* result = nullptr;
    const int rc = getaddrinfo(parsed->host.c_str(), nullptr, &hints, &result);
    if (rc != 0) {
        if (!proxy.empty()) return proxied();
        return UrlCheck{false, "could not resolve host '" + parsed->host + "'", parsed->host};
    }

    bool private_hit = false;
    std::vector<std::string> resolved_addresses;
    for (const addrinfo* it = result; it != nullptr; it = it->ai_next) {
        if (it->ai_family == AF_INET) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
            if (IsPrivateOrLocalIPv4(sin->sin_addr)) {
                private_hit = true;
                break;
            }
            char buf[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) {
                resolved_addresses.emplace_back(buf);
            }
        } else if (it->ai_family == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(it->ai_addr);
            if (IsPrivateOrLocalIPv6(sin6->sin6_addr)) {
                private_hit = true;
                break;
            }
            char buf[INET6_ADDRSTRLEN];
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)) != nullptr) {
                resolved_addresses.emplace_back(buf);
            }
        }
    }
    freeaddrinfo(result);

    if (private_hit) {
        return UrlCheck{false,
                        "host '" + parsed->host +
                            "' resolves to a private, loopback, or link-local address",
                        parsed->host};
    }
    if (!proxy.empty()) return proxied();

    // The addresses just vetted are what gets PINNED below (see UrlCheck's
    // comment for the why) -- ok=true with an empty resolve_entries reads to
    // the caller as "pinning not needed" (fetch_tool.cpp's allow_private_hosts
    // case), so every path from here on that cannot produce a pin must fail
    // closed instead, or the caller forwards the request unpinned believing
    // it is vetted.
    if (resolved_addresses.empty()) {
        // Every AF_INET/AF_INET6 answer was private (and already returned
        // above via private_hit) or none survived inet_ntop -- either way,
        // there is nothing left to pin the connection to.
        return UrlCheck{false,
                        "could not resolve a usable address for host '" + parsed->host + "'",
                        parsed->host};
    }

    // Entries need a numeric port: an explicit one only counts if it is all
    // digits, otherwise the scheme default.
    std::string port = parsed->port;
    if (port.empty()) {
        port = (scheme == "https") ? "443" : "80";
    } else if (port.find_first_not_of("0123456789") != std::string::npos) {
        // A garbage port cannot be pinned into a resolve entry either --
        // this used to fall back to an unpinned allow ("libcurl will reject
        // the URL itself"), but that reasoning only covers the request
        // actually failing; it does not cover the DNS-rebinding window the
        // pin exists to close.
        return UrlCheck{false, "URL has a malformed port '" + parsed->port + "'", parsed->host};
    }
    UrlCheck out{true, "", parsed->host};
    // A host that is itself an IPv6 literal needs the same bracketing in the
    // entry's HOST field as in its ADDR field, or the colon-split entry is
    // ambiguous.
    const std::string host_part =
        parsed->host.find(':') != std::string::npos ? "[" + parsed->host + "]" : parsed->host;
    // ONE entry, every address comma-joined -- not one entry per address.
    // CURLOPT_RESOLVE keys entries by host:port, and libcurl discards the
    // earlier entry for a repeated key, so pushing one per address silently
    // dropped every address but the last. A dual-stack host with the AAAA
    // record last (common with no working IPv6 route) then pinned to v6
    // only and failed to connect, when the v4 fallback was right there.
    std::string entry = host_part + ":" + port + ":";
    for (std::size_t i = 0; i < resolved_addresses.size(); ++i) {
        if (i != 0) entry += ',';
        // CURLOPT_RESOLVE wants IPv6 addresses bracketed.
        const auto& address = resolved_addresses[i];
        entry += address.find(':') != std::string::npos ? "[" + address + "]" : address;
    }
    // The transfer goes to the URL as written: pinned under the dotted
    // spelling too, so a libcurl keying the entry on it never re-resolves.
    if (parsed->trailing_dot) {
        out.resolve_entries.push_back(host_part + "." + entry.substr(host_part.size()));
    }
    out.resolve_entries.push_back(std::move(entry));
    return out;
}

}  // namespace minimal::tools_web
