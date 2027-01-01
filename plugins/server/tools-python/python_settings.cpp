#include "python_settings.hpp"

#include <filesystem>
#include <memory>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

namespace minimal::tools_python {

PythonSettings ParsePythonSettings(const nlohmann::json& config) {
    PythonSettings settings;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName, "tools-python"));
    reader.Describe("python", {"Fallback interpreter (bare python and venv creation), "
                               "resolved on PATH."});
    reader.Describe("startup_timeout_s", {"Spawn + handshake window for a new interpreter."});
    reader.Describe("install_timeout_s", {"Bound on venv creation / package installation."});
    reader.Describe("grace_s", {"How long python_interrupt waits for the code to react, and "
                                "how long a request's kill deadline waits after its interrupt "
                                "before the hard kill."});
    reader.Describe("rlimit_cpu_s", {"RLIMIT_CPU backstop for the interpreter. 0 = off."});
    reader.Describe("max_output_bytes", {"Bounds the persisted result text per request."});
    reader.Describe("max_capture_bytes", {"Per-field capture cap (stdout, stderr, result, ...)."});
    reader.Describe("max_file_size_bytes", {"RLIMIT_FSIZE backstop for files the code writes."});
    reader.Describe("memory_max_percent",
                    {"Interpreter memory ceiling, percent of RAM (Linux systemd scope); 0 = none."});
    reader.Describe("stream_head_bytes", {"Live-output ring: the first bytes kept."});
    reader.Describe("stream_tail_bytes", {"Live-output ring: the last bytes kept."});
    settings.python = reader.String("python", settings.python, /*allow_empty=*/false);
    // Every duration is in SECONDS and says so in its key.
    settings.startup_timeout =
        reader.Int("startup_timeout_s", settings.startup_timeout, 1, kMaxSaneRuntimeSeconds);
    settings.install_timeout =
        reader.Int("install_timeout_s", settings.install_timeout, 1, kMaxSaneRuntimeSeconds);
    settings.grace_seconds = reader.Int("grace_s", settings.grace_seconds, 1, kMaxSaneRuntimeSeconds);
    settings.rlimit_cpu_seconds =
        reader.Int("rlimit_cpu_s", settings.rlimit_cpu_seconds, 0, kMaxSaneRuntimeSeconds);
    settings.max_output_bytes = reader.Int("max_output_bytes", settings.max_output_bytes, 1);
    settings.max_capture_bytes = reader.Int("max_capture_bytes", settings.max_capture_bytes, 1);
    settings.max_file_size_bytes =
        reader.Int("max_file_size_bytes", settings.max_file_size_bytes, 1);
    settings.memory_max_percent = static_cast<int>(
        reader.Int("memory_max_percent", settings.memory_max_percent, 0, common::kWholePercent));
    settings.stream_head_bytes = reader.Int("stream_head_bytes", settings.stream_head_bytes, 1);
    settings.stream_tail_bytes = reader.Int("stream_tail_bytes", settings.stream_tail_bytes, 1);
    reader.Finish();
    return settings;
}

PythonSlice ParseSlice(const nlohmann::json* options) {
    PythonSlice slice;
    if (options == nullptr || options->is_null()) return slice;
    // The preset's options: strict like the plugin config, so a typo'd
    // `package:` is named instead of declaring nothing.
    // Labelled as the entry: the preset's resolve names the preset.
    config::Reader reader(*options, "plugins: tools-python", "options");
    slice.packages = reader.StringList("packages");
    // Specs go to pip/uv argv verbatim, where a leading '-' is an option
    // (--index-url, -e): a spec must not change how the installer runs. A
    // spec may still name where its own package comes from -- a URL, a path,
    // `name @ url` -- as any pip requirement may: what a preset installs is its
    // author's choice. The presets this project ships name registry packages
    // only (bundled_assets_test).
    for (const auto& spec : slice.packages) {
        if (!spec.empty() && spec.front() == '-') {
            reader.Fail("packages", "'" + spec + "' starts with '-', which the installer would "
                                    "read as an option, not a package");
        }
    }
    slice.requirements = reader.StringList("requirements");
    // A requirements file is read by the installer, options and all
    // (--index-url, -e): only the project's own files may be named, never one
    // outside it. Absolute and `..`-escaping paths are refused here; a path
    // a symlink carries out of the project is refused at install time
    // (EnsurePackages), where the project root is known.
    // (StringList already refused an empty entry.)
    for (const auto& path : slice.requirements) {
        const std::filesystem::path normal = std::filesystem::path(path).lexically_normal();
        const bool escapes =
            path.front() == '-' || normal.is_absolute() ||
            normal.has_root_name() || (!normal.empty() && *normal.begin() == "..");
        if (escapes) {
            reader.Fail("requirements", "'" + path + "' is not a path inside the project");
        }
    }
    reader.Finish();
    return slice;
}

agent::PresetStateBinder MakeSliceBinder() {
    return [](const agent::PresetStateContext& ctx) -> config::PresetState {
        if (ctx.options == nullptr) return nullptr;
        return std::make_shared<const PythonSlice>(ParseSlice(ctx.options));
    };
}

}  // namespace minimal::tools_python
