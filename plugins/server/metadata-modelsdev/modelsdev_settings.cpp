#include "modelsdev_settings.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/clock.hpp"

namespace minimal::metadata_modelsdev {

Settings ParseSettings(const nlohmann::json& config) {
    Settings settings;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName, kPluginName));
    reader.Describe("refresh_hours",
                    {"Age at which the stored catalog is downloaded again, in the background, "
                     "at the next lookup."});
    reader.Describe("fetch_timeout_ms", {"Bound on one download of the catalog."});
    // At least an hour: the refresh runs at a lookup once the copy is this
    // old, so a zero interval would download again at every lookup.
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

}  // namespace minimal::metadata_modelsdev
