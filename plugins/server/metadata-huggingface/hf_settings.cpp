#include "hf_settings.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

#include "minimal/common/clock.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::metadata_huggingface {

Settings ParseSettings(const nlohmann::json& config) {
    Settings settings;
    config::Reader reader(config,
                          common::PluginConfigLabel(common::kPluginConfigDirName, kPluginName));
    reader.Describe("refresh_hours",
                    {"Age at which a stored answer is checked against Hugging Face again, at the "
                     "next lookup of its model."});
    reader.Describe("fetch_timeout_ms", {"Bound on one request to the Hugging Face API."});
    // At least an hour: a zero interval would ask again at every lookup.
    const std::int64_t max_hours =
        std::chrono::duration_cast<std::chrono::hours>(common::kMaxDeadline).count();
    settings.refresh_interval = std::chrono::hours(
        reader.Int("refresh_hours", settings.refresh_interval.count(), 1, max_hours));
    settings.fetch_timeout = std::chrono::milliseconds(reader.Int(
        "fetch_timeout_ms", settings.fetch_timeout.count(), 1,
        std::min<std::int64_t>(std::numeric_limits<int>::max(), common::kMaxDeadline.count())));
    reader.Finish();
    return settings;
}

}  // namespace minimal::metadata_huggingface
