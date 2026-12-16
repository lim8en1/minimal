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

    // Live: the budget and the body cap are read per use. Restart: the write
    // tools' permission category is fixed when they are registered.
    reader.Describe("budget_tokens",
                    {"Estimated tokens saved entries may spend in each session's context "
                     "(this project's plus global; facts and learned skills). A save that "
                     "would exceed it fails.",
                     kLive});
    reader.Describe("max_body_bytes", {"Largest body of one entry.", kLive});
    reader.Describe("writes_prompt", {"false = memory_save and memory_forget go through "
                                      "without a prompt."});

    out.budget_tokens = static_cast<int>(
        reader.Int("budget_tokens", out.budget_tokens, kMinBudgetTokens, kIntMax));
    out.max_body_bytes = static_cast<int>(
        reader.Int("max_body_bytes", out.max_body_bytes, kMinBodyBytes, kIntMax));
    out.writes_prompt = reader.Bool("writes_prompt", out.writes_prompt);
    reader.Finish();
    return out;
}

}  // namespace minimal::memory
