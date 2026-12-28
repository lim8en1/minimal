#include "bash_settings.hpp"

#include <limits>

#include "minimal/common/clock.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::tools_bash {

BashSettings ParseBashSettings(const nlohmann::json& config) {
    BashSettings settings;
    // The plugin's own plugins.d/tools-bash.json -- flat, because every knob
    // belongs to this one tool. The limits are live: read per call, and never
    // quoted in the tool's definition. The shell and inherit_env seed
    // per-session state held for the process.
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName, "tools-bash"));
    constexpr auto kLive = config::ApplyPolicy::kLive;
    reader.Describe("max_background_tasks", {"Per-session cap on live background tasks.", kLive});
    reader.Describe("max_output_bytes", {"Bounds the persisted result the model sees.", kLive});
    reader.Describe("max_file_size_bytes",
                    {"RLIMIT_FSIZE backstop for files a command writes.", kLive});
    reader.Describe("memory_max_percent",
                    {"Per-command memory ceiling, percent of RAM (Linux systemd scope); "
                     "0 = none.",
                     kLive});
    reader.Describe("shell", {"The POSIX shell (or a wrapper entering a container)."});
    reader.Describe("inherit_env", {"How the session environment is seeded: \"allowlist\" "
                                    "($HOME, $PATH, ...) or \"all\" (includes API keys)."});
    settings.max_output_bytes = reader.Int("max_output_bytes", settings.max_output_bytes, 1);
    settings.max_file_size_bytes =
        reader.Int("max_file_size_bytes", settings.max_file_size_bytes, 1);
    settings.max_background_tasks = static_cast<int>(
        reader.Int("max_background_tasks", settings.max_background_tasks, 1,
                   std::numeric_limits<int>::max()));
    settings.memory_max_percent = static_cast<int>(
        reader.Int("memory_max_percent", settings.memory_max_percent, 0, common::kWholePercent));
    settings.shell = reader.String("shell", settings.shell, /*allow_empty=*/false);
    // A typo'd mode must not silently mean "allowlist" (or worse, "all").
    settings.inherit_env = reader.Enum("inherit_env", settings.inherit_env, {"allowlist", "all"});
    reader.Finish();
    return settings;
}

}  // namespace minimal::tools_bash
