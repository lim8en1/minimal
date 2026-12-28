#pragma once

// plugins.d/metadata-huggingface.json: when a stored answer is checked
// again, and how long one request may take. Both are read at startup (the
// catalog holds them for the process lifetime).

#include <chrono>

#include <nlohmann/json.hpp>

#include "policy.hpp"

namespace minimal::metadata_huggingface {

inline constexpr const char* kPluginName = "metadata-huggingface";

struct Settings {
    std::chrono::hours refresh_interval{kDefaultRefreshHours};
    std::chrono::milliseconds fetch_timeout = kDefaultFetchTimeout;
};

// Throws std::runtime_error naming the file and the field on a bad value or
// an unknown key.
Settings ParseSettings(const nlohmann::json& config);

}  // namespace minimal::metadata_huggingface
