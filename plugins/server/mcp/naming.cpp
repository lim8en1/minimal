#include "minimal/mcp/naming.hpp"

#include <algorithm>
#include <cctype>
#include <string>

#include "policy.hpp"

namespace minimal::mcp {

namespace {

bool HasDisallowedCharacter(std::string_view name) {
    return std::any_of(name.begin(), name.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        // Space, C0 controls, and DEL: all corrupt a name the model must read
        // and call back verbatim.
        return u == ' ' || std::iscntrl(u);
    });
}

bool ProviderSafeCharacters(std::string_view name) {
    return std::all_of(name.begin(), name.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        // Not isalnum: that is locale-dependent, and the provider rule is ASCII.
        return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
               u == '_' || u == '-';
    });
}

// The longest server name that leaves `mcp__<server>__` room for a
// one-character tool name within kMaxToolNameBytes.
std::size_t MaxProviderSafeServerNameBytes() {
    return kMaxToolNameBytes - McpGroup("").size() - 1;
}

}  // namespace

bool IsProviderSafeToolName(std::string_view namespaced_name) {
    return !namespaced_name.empty() && namespaced_name.size() <= kMaxToolNameBytes &&
           ProviderSafeCharacters(namespaced_name);
}

bool IsProviderSafeServerName(std::string_view server_name) {
    return !server_name.empty() && server_name.size() <= MaxProviderSafeServerNameBytes() &&
           ProviderSafeCharacters(server_name);
}

std::string McpServerNameProblem(std::string_view server_name) {
    if (!IsValidMcpServerName(server_name)) {
        return "cannot be namespaced (contains '__', ends with '_', or contains whitespace "
               "or control characters)";
    }
    if (!IsProviderSafeServerName(server_name)) {
        return "cannot prefix tool names: providers accept only ASCII letters, digits, '_' "
               "and '-', and at most " +
               std::to_string(MaxProviderSafeServerNameBytes()) +
               " characters for the server, so that mcp__<server>__<tool> fits in " +
               std::to_string(kMaxToolNameBytes);
    }
    return {};
}

bool IsValidMcpServerName(std::string_view server_name) {
    // Trailing '_' is rejected too: McpServerOf splits at the FIRST "__", so
    // server "a" + tool "_x" and server "a_" + tool "x" would both mangle to
    // "mcp__a___x". With "a_" invalid, that collision class cannot exist.
    return !server_name.empty() && server_name.find(kMcpSeparator) == std::string_view::npos &&
           server_name.back() != '_' && !HasDisallowedCharacter(server_name);
}

bool IsValidMcpToolName(std::string_view tool_name) {
    // No trailing-'_' rule: that one keeps the SERVER segment unambiguous
    // before the separator; the tool segment is the rest of the name, never
    // split again.
    return !tool_name.empty() && tool_name.find(kMcpSeparator) == std::string_view::npos &&
           !HasDisallowedCharacter(tool_name);
}

std::string McpToolName(std::string_view server_name, std::string_view tool_name) {
    std::string out;
    out.reserve(kMcpPrefix.size() + server_name.size() + kMcpSeparator.size() + tool_name.size());
    out.append(kMcpPrefix);
    out.append(server_name);
    out.append(kMcpSeparator);
    out.append(tool_name);
    return out;
}

std::string McpGroup(std::string_view server_name) {
    std::string out;
    out.reserve(kMcpPrefix.size() + server_name.size() + kMcpSeparator.size());
    out.append(kMcpPrefix);
    out.append(server_name);
    out.append(kMcpSeparator);
    return out;
}

std::string McpServerOf(std::string_view tool_name) {
    if (tool_name.substr(0, kMcpPrefix.size()) != kMcpPrefix) return {};
    const auto rest = tool_name.substr(kMcpPrefix.size());
    const auto sep = rest.find(kMcpSeparator);
    if (sep == std::string_view::npos) return {};
    return std::string(rest.substr(0, sep));
}

}  // namespace minimal::mcp
