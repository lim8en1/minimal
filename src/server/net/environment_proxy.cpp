// EnvironmentProxyFor: libcurl's environment proxy rules, restated so a
// caller can know the route before the transfer (tools-web decides between
// pinning the vetted addresses and handing the name to a proxy). The request
// then names its route explicitly (HttpRequest::proxy, or a pin with no
// proxy), so where this and libcurl's own reading of an odd no_proxy entry
// differ, the route is still the one the caller vetted.

#include "minimal/net/http_client.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace minimal::net {

namespace {

std::optional<std::string> Env(const std::string& name) {
    const char* value = std::getenv(name.c_str());
    if (value == nullptr) return std::nullopt;
    return std::string(value);
}

bool EqualsCI(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

// `address` inside `network`/`bits` (0 = the whole address, as libcurl
// reads a bare address); both the same family, given as raw bytes.
bool PrefixMatches(const unsigned char* address, const unsigned char* network,
                   unsigned int bits, unsigned int width) {
    if (bits == 0) bits = width;
    if (bits > width) return false;
    const unsigned int whole = bits / 8;
    if (std::memcmp(address, network, whole) != 0) return false;
    const unsigned int rest = bits % 8;
    if (rest == 0) return true;
    const auto mask = static_cast<unsigned char>(0xFF << (8 - rest));
    return (address[whole] & mask) == (network[whole] & mask);
}

// One no_proxy entry against an address host: `addr` or `addr/bits`.
bool AddressEntryMatches(int family, const unsigned char* host, std::string_view entry) {
    std::string network(entry);
    unsigned int bits = 0;
    if (const auto slash = network.find('/'); slash != std::string::npos) {
        // Unparsable leaves 0, the whole address -- as libcurl's atoi reads it.
        std::from_chars(network.data() + slash + 1, network.data() + network.size(), bits);
        network.resize(slash);
    }
    unsigned char parsed[sizeof(in6_addr)];
    if (inet_pton(family, network.c_str(), parsed) != 1) return false;
    const unsigned int width = family == AF_INET ? 32 : 128;
    return PrefixMatches(host, parsed, bits, width);
}

// One no_proxy entry against a name: the name itself or a parent domain,
// a leading or trailing dot ignored.
bool NameEntryMatches(std::string_view name, std::string_view entry) {
    if (!entry.empty() && entry.back() == '.') entry.remove_suffix(1);
    if (!entry.empty() && entry.front() == '.') entry.remove_prefix(1);
    if (entry.empty() || entry.size() > name.size()) return false;
    if (entry.size() == name.size()) return EqualsCI(entry, name);
    return name[name.size() - entry.size() - 1] == '.' &&
           EqualsCI(entry, name.substr(name.size() - entry.size()));
}

bool NoProxyMatches(std::string_view host, const std::string& no_proxy) {
    if (no_proxy == "*") return true;
    unsigned char address[sizeof(in6_addr)];
    const std::string host_text(host);
    int family = 0;
    if (inet_pton(AF_INET, host_text.c_str(), address) == 1) {
        family = AF_INET;
    } else if (inet_pton(AF_INET6, host_text.c_str(), address) == 1) {
        family = AF_INET6;
    } else if (!host.empty() && host.back() == '.') {
        host.remove_suffix(1);
    }
    std::size_t at = 0;
    while (at < no_proxy.size()) {
        const auto begin = no_proxy.find_first_not_of(" \t,", at);
        if (begin == std::string::npos) break;
        auto end = no_proxy.find_first_of(" \t,", begin);
        if (end == std::string::npos) end = no_proxy.size();
        const std::string_view entry(no_proxy.data() + begin, end - begin);
        const bool match = family != 0 ? AddressEntryMatches(family, address, entry)
                                       : NameEntryMatches(host, entry);
        if (match) return true;
        at = end;
    }
    return false;
}

}  // namespace

std::string EnvironmentProxyFor(std::string_view scheme, std::string_view host) {
    if (host.empty()) return "";
    auto no_proxy = Env("no_proxy");
    if (!no_proxy) no_proxy = Env("NO_PROXY");
    if (no_proxy && NoProxyMatches(host, *no_proxy)) return "";

    std::string name;
    for (const char c : scheme) name += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    name += "_proxy";
    auto proxy = Env(name);
    // HTTP_PROXY is never read: a CGI program's environment carries the
    // request's `Proxy:` header under that name (httpoxy).
    if (!proxy && name != "http_proxy") {
        std::string upper;
        for (const char c : name) upper += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        proxy = Env(upper);
    }
    if (!proxy) proxy = Env("all_proxy");
    if (!proxy) proxy = Env("ALL_PROXY");
    return proxy.value_or("");
}

}  // namespace minimal::net
