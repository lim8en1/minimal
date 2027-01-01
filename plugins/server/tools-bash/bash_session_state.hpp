#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "bash_state_service.hpp"

namespace minimal::tools_bash {

// One session's persistent shell state: cwd and environment ONLY. The process
// is per-call (stateless); this map is what makes `cd`/`export` chain across
// calls -- and what makes operator-rejection tolerable, since a denied command
// leaves no half-mutated interpreter behind.
struct SessionShellState {
    std::filesystem::path cwd;
    // Sorted, so the envp handed to exec has deterministic order.
    std::map<std::string, std::string> env;
    // Which seeding of the session's entry this was read from: a call hands
    // it back to SetState, which drops the adoption when a Reset or Erase
    // re-seeded the entry since (BashSessionStateStore::SetState).
    std::uint64_t generation = 0;
};

// Plugin-owned and keyed by session id -- core holds no bash state (see the
// plugin's header comment). Without OnSessionEnded this map would grow for the
// process lifetime; EraseEnded() is that hook, called from
// BashSessionObserver in this plugin's plugin.cpp.
//
// Implements the shipped BashSessionStateService contract so the store can be
// Provided under kBashStateServiceName; the virtual surface is exactly that
// interface's, which is what keeps the service narrow.
class BashSessionStateStore : public BashSessionStateService {
public:
    // inherit_env: "allowlist" (default) seeds a filtered environment -- the
    // server process's environment carries provider API keys and anything else
    // the operator exported, and a seed of ALL of it let a model-authored
    // `env` dump credentials into the transcript and the persisted store. The
    // allowlist is what the model legitimately needs ($HOME, $PATH, $TMPDIR);
    // "all" restores the old behavior as an explicit operator choice.
    explicit BashSessionStateStore(std::string inherit_env = "allowlist")
        : inherit_env_(std::move(inherit_env)) {}

    // Existing state, or a fresh one seeded from `project_root` (bash's initial
    // cwd) and the (filtered, by default) process environment. `lifetime` is
    // the calling session's (ToolContext::session_lifetime): the entry
    // remembers it, so EraseEnded can tell a resumed session's state from
    // the ended one's.
    SessionShellState Snapshot(const std::string& session_id,
                               const std::filesystem::path& project_root,
                               const std::weak_ptr<const void>& lifetime = {});

    // What Snapshot returns right after a Reset, without resetting: the seed
    // for `project_root`. Disclosure of a `restart: true` call resolves
    // against it, as the command will run in it.
    SessionShellState Fresh(const std::filesystem::path& project_root) const;

    // The session's cwd, read without seeding: nullopt before anything ran
    // or was disclosed for it -- the shell then starts at the project root.
    std::optional<std::filesystem::path> Cwd(const std::string& session_id) const;

    // Applied wholesale from what the shell reported on its state channel after a
    // command finished. Wholesale rather than per-variable because `unset` and
    // any `export` inside the command must both be reflected -- a merge would
    // resurrect variables the command deliberately removed. `generation` is
    // the one of the Snapshot the command ran from: a Reset or Erase since
    // (a service consumer, /restart-shell) wins over the late adoption of a
    // command that was already running. True when adopted.
    bool SetState(const std::string& session_id, std::uint64_t generation,
                  std::filesystem::path cwd, std::map<std::string, std::string> env);

    // Back to the seed: project_root + a fresh copy of the process environment.
    void Reset(const std::string& session_id,
               const std::filesystem::path& project_root) override;

    void Erase(const std::string& session_id) override;

    // OnSessionEnded's erase. That notification is asynchronous, so a session
    // resumed under the same id may already have run a command when it
    // arrives: an entry a live session's call last touched is kept.
    void EraseEnded(const std::string& session_id);

    // Observable so a test can assert that OnSessionEnded actually shrank the
    // map -- "no longer leaks" is not a claim inspection can settle.
    bool Has(const std::string& session_id) const;
    std::size_t size() const;

private:
    SessionShellState Seed(const std::filesystem::path& project_root) const;

    struct Entry {
        SessionShellState state;
        std::weak_ptr<const void> owner;  // the session that last took a snapshot
    };

    std::string inherit_env_;
    mutable std::mutex mutex_;
    // Process-wide rather than per entry: an entry erased and seeded again
    // must not reuse a generation a running command still holds.
    std::uint64_t next_generation_ = 1;
    std::unordered_map<std::string, Entry> states_;
};

}  // namespace minimal::tools_bash
