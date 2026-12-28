#include "minimal/agent/stop_code.hpp"

#include <algorithm>

#include "minimal/agent/policy.hpp"

namespace minimal::agent {

bool IsValidStopCode(std::string_view code) {
    if (code.empty() || code.size() > kMaxStopCodeChars) return false;
    return std::all_of(code.begin(), code.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

std::string CheckedStopCode(const std::string& plugin, const std::string& code,
                            common::Logger& logger) {
    if (code.empty() || IsValidStopCode(code)) return code;
    logger.warn("plugin '{}' gave a malformed stop code '{}'; dropped (codes are [a-z0-9_]+, at "
                "most {} characters)",
                plugin, code.substr(0, kMaxStopCodeChars), kMaxStopCodeChars);
    return {};
}

}  // namespace minimal::agent
