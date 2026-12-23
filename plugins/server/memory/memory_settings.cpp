#include "memory_settings.hpp"

#include <limits>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::memory {

MemorySettings ParseMemorySettings(const nlohmann::json& config) {
    MemorySettings out;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName, "memory"));
    constexpr int kIntMax = std::numeric_limits<int>::max();
    constexpr auto kLive = config::ApplyPolicy::kLive;

    // Live: both are read per use.
    reader.Describe("budget_tokens",
                    {"Estimated tokens saved entries may spend in each session's context "
                     "(this project's plus global; facts and learned skills). A save that "
                     "would exceed it fails.",
                     kLive});
    reader.Describe("max_body_bytes", {"Largest body of one entry.", kLive});

    out.budget_tokens = static_cast<int>(
        reader.Int("budget_tokens", out.budget_tokens, kMinBudgetTokens, kIntMax));
    out.max_body_bytes = static_cast<int>(
        reader.Int("max_body_bytes", out.max_body_bytes, kMinBodyBytes, kIntMax));
    reader.Finish();
    return out;
}

}  // namespace minimal::memory
