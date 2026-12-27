#pragma once

// plugins.d/metadata-modelsdev.json: when the stored catalog is refetched, and
// how long one download may take. Both are read at startup (the catalog holds
// them for the process lifetime).

#include <chrono>

#include <nlohmann/json.hpp>

#include "policy.hpp"

namespace minimal::metadata_modelsdev {

inline constexpr const char* kPluginName = "metadata-modelsdev";

struct Settings {
    std::chrono::hours refresh_interval{kDefaultRefreshHours};
    std::chrono::milliseconds fetch_timeout = kDefaultFetchTimeout;
};

// Throws std::runtime_error naming the file and the field on a bad value or
// an unknown key.
Settings ParseSettings(const nlohmann::json& config);

}  // namespace minimal::metadata_modelsdev
