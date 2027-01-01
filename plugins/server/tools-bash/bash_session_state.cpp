#include "bash_session_state.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <unistd.h>

// POSIX declares it in <unistd.h> only under feature-test macros that C++ mode
// does not guarantee; declare it ourselves.
extern char** environ;

namespace minimal::tools_bash {
namespace {

// The server process's environment, as a sorted map. `environ` is a POSIX
// global; reading it here (at seed time, under our lock) is the only access.
// The server's environment carries every credential the process holds --
// provider API keys read through "env:" references, operator exports -- and the
// default seed USED to be all of it: a model-authored `env` then persisted
// credentials into the transcript, where any later network-capable command
// could read them. The allowlist is the intersection of "the model expects
// $HOME & co" and "the model has no business reading secrets"; `inherit_env:
// "all"` in the plugin config restores the full seed as an explicit choice.
constexpr const char* kEnvAllowlist[] = {
    "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TERM", "TERM_PROGRAM",
    "LANG", "TMPDIR",
};
constexpr const char* kEnvAllowlistPrefixes[] = {"LC_"};

std::map<std::string, std::string> ProcessEnvironment(bool inherit_all) {
    std::map<std::string, std::string> env;
    if (environ == nullptr) return env;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const char* equals = std::strchr(*entry, '=');
        if (equals == nullptr || equals == *entry) continue;  // malformed / empty key
        const std::string key(*entry, equals - *entry);
        if (!inherit_all) {
            const bool allowed =
                std::any_of(std::begin(kEnvAllowlist), std::end(kEnvAllowlist),
                            [&](const char* name) { return key == name; }) ||
                std::any_of(std::begin(kEnvAllowlistPrefixes),
                            std::end(kEnvAllowlistPrefixes),
                            [&](const char* prefix) {
                                return key.rfind(prefix, 0) == 0;
                            });
            if (!allowed) continue;
        }
        env.emplace(key, equals + 1);
    }
    return env;
}

}  // namespace

SessionShellState BashSessionStateStore::Seed(const std::filesystem::path& project_root) const {
    SessionShellState state;
    // Canonical so `pwd` and cd-then-`..` agree with confine()'s canonicalized
    // results (on macOS /var is a symlink to /private/var). A missing root falls
    // back to the raw path: the sanity check owns that failure, not the seed.
    std::error_code ec;
    const auto canonical = std::filesystem::canonical(project_root, ec);
    state.cwd = ec ? project_root : canonical;
    state.env = ProcessEnvironment(inherit_env_ == "all");
    return state;
}

SessionShellState BashSessionStateStore::Snapshot(const std::string& session_id,
                                                  const std::filesystem::path& project_root,
                                                  const std::weak_ptr<const void>& lifetime) {
    std::lock_guard lock(mutex_);
    auto it = states_.find(session_id);
    if (it == states_.end()) {
        SessionShellState seed = Seed(project_root);
        seed.generation = next_generation_++;
        it = states_.emplace(session_id, Entry{std::move(seed), {}}).first;
    }
    if (!lifetime.expired()) it->second.owner = lifetime;
    return it->second.state;
}

SessionShellState BashSessionStateStore::Fresh(const std::filesystem::path& project_root) const {
    return Seed(project_root);
}

std::optional<std::filesystem::path> BashSessionStateStore::Cwd(
    const std::string& session_id) const {
    std::lock_guard lock(mutex_);
    const auto it = states_.find(session_id);
    if (it == states_.end()) return std::nullopt;
    return it->second.state.cwd;
}

bool BashSessionStateStore::SetState(const std::string& session_id, std::uint64_t generation,
                                     std::filesystem::path cwd,
                                     std::map<std::string, std::string> env) {
    std::lock_guard lock(mutex_);
    auto it = states_.find(session_id);
    if (it == states_.end() || it->second.state.generation != generation) return false;
    it->second.state.cwd = std::move(cwd);
    it->second.state.env = std::move(env);
    return true;
}

void BashSessionStateStore::Reset(const std::string& session_id,
                                  const std::filesystem::path& project_root) {
    std::lock_guard lock(mutex_);
    SessionShellState seed = Seed(project_root);
    seed.generation = next_generation_++;
    states_[session_id].state = std::move(seed);
}

void BashSessionStateStore::Erase(const std::string& session_id) {
    std::lock_guard lock(mutex_);
    states_.erase(session_id);
}

void BashSessionStateStore::EraseEnded(const std::string& session_id) {
    std::lock_guard lock(mutex_);
    const auto it = states_.find(session_id);
    if (it != states_.end() && it->second.owner.expired()) states_.erase(it);
}

bool BashSessionStateStore::Has(const std::string& session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return states_.find(session_id) != states_.end();
}

std::size_t BashSessionStateStore::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return states_.size();
}

}  // namespace minimal::tools_bash
