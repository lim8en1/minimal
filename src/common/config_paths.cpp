#include "minimal/common/config_paths.hpp"

#include "minimal/common/env.hpp"

#include <cstdio>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>

namespace minimal::common {
namespace {

// `what` names the directory being resolved: DataDir() lands here too.
// A relative $HOME is refused like a relative XDG or MINIMAL_* value (see
// AbsoluteOrWarn): the client would resolve it against its cwd and a spawned
// server against "/". Last in line, it has no fallback, so it throws.
std::filesystem::path HomeOrThrow(const char* what) {
    if (auto home = LookupEnv("HOME")) {
        if (std::filesystem::path(*home).is_absolute()) return *home;
        throw std::runtime_error(std::string("cannot resolve ") + what +
                                 " directory: $HOME is relative ('" + *home + "')");
    }
    throw std::runtime_error(std::string("cannot resolve ") + what + " directory: $HOME is unset");
}

// A directory named by an env var must be ABSOLUTE, whichever var it is: a
// spawned server chdir's to "/", so a relative value would resolve under /
// there and against the cwd in the client -- two processes, two different
// directories. Rejected (with the next candidate standing in), like an unset
// var. `reason` names why absoluteness is required, since XDG has a spec to
// cite and our own escape hatches do not.
std::optional<std::filesystem::path> AbsoluteOrWarn(const char* env_name, const char* reason) {
    auto value = LookupEnv(env_name);
    if (!value) return std::nullopt;
    std::filesystem::path dir(*value);
    if (dir.is_absolute()) return dir;
    // Once per variable, straight to stderr -- not DefaultLogger: the first
    // resolution runs before ConfigureLogging in both mains (the log path is
    // under DataDir()), when spdlog's default logger writes to STDOUT, which
    // carries `minimal run --output-format jsonl` and `minimal status-bar`'s
    // output. Once, so a later resolution -- under the TUI's alternate screen
    // -- never writes to the terminal.
    static std::mutex warned_mutex;
    static std::set<std::string> warned;
    const std::lock_guard<std::mutex> lock(warned_mutex);
    if (warned.insert(env_name).second) {
        std::fprintf(stderr,
                     "minimal: warning: %s='%s' is relative; %s -- ignored, using the default "
                     "location\n",
                     env_name, value->c_str(), reason);
    }
    return std::nullopt;
}

// The XDG variable if it answers, else $HOME/<suffix>.
//
// The fallback is a SUFFIX rather than a ready-made path because building it
// eagerly at the call site meant HomeOrThrow() ran unconditionally: an absolute
// XDG_CONFIG_HOME with $HOME unset (a systemd unit with no User=, a scratch
// container, a test that clears HOME) threw "$HOME is unset" even though XDG had
// fully answered the question -- and a throw there ends the whole command at
// startup (both mains catch it and exit with the message).
std::filesystem::path XdgDirOr(const char* env_name, const std::filesystem::path& home_suffix,
                               const char* what) {
    if (auto dir = AbsoluteOrWarn(env_name, "the XDG spec requires an absolute path")) return *dir;
    return HomeOrThrow(what) / home_suffix;
}

// The MINIMAL_* escape hatches get the same absolute-path rule as XDG, for the
// same reason: SpawnDetached execl's with the inherited environ after chdir("/")
// (src/client/server_spawn.cpp), so a relative override resolves under / in the
// server and under the cwd in the client -- divergent sessions.db, secrets.json,
// plugin storage and logs, with a socket path that still connects (it is
// anchored with std::filesystem::absolute) so nothing looks wrong.
constexpr const char* kOverrideMustBeAbsolute =
    "an override is resolved by both the client and the server, which do not share a "
    "working directory";

}  // namespace

std::filesystem::path ConfigDir() {
    if (auto override_dir = AbsoluteOrWarn("MINIMAL_CONFIG_DIR", kOverrideMustBeAbsolute)) {
        return *override_dir;
    }
    return XdgDirOr("XDG_CONFIG_HOME", ".config", "config") / "minimal";
}

std::filesystem::path DataDir() {
    // MINIMAL_DATA_DIR: the same explicit escape hatch MINIMAL_CONFIG_DIR is
    // for config -- an isolated runtime state dir (sessions, logs) without
    // touching XDG_DATA_HOME for everything else on the machine.
    if (auto override_dir = AbsoluteOrWarn("MINIMAL_DATA_DIR", kOverrideMustBeAbsolute)) {
        return *override_dir;
    }
    return XdgDirOr("XDG_DATA_HOME", std::filesystem::path(".local") / "share", "data") / "minimal";
}

}  // namespace minimal::common
