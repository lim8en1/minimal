#pragma once

// Reloadable caches: the one way a cache of prompt content is brought back in
// step with the files it was read from. An SDK header.
//
// Prompt content -- agent presets, prompts/*.md, skills, markdown commands,
// project instructions -- is read when it is used, so an edit reaches the next
// session without a restart. Most of it needs nothing here: it is read afresh
// every time (a preset at each resolve), or checks its own stat fingerprint on
// use (the skills index, project commands). A cache that holds file content
// past that -- text a plugin read at registration, a catalog parsed at startup
// -- registers a refresh here, and core runs every registered refresh:
//
//   - when a session starts (created, resumed, forked or spawned), before it
//     is built -- after its preset resolves, which reads no registered cache
//     -- so a new session sees the files as they are now; and
//   - on /reload, which then rebuilds that one session's prompt and tools
//     from the refreshed content, and shows the person what each cache found.
//
// A refresh must be cheap when nothing changed (a stat, a size compare): it
// runs at every session start. It may run on any thread, concurrently with
// itself and with the cache's readers, and must not block on a session.
//
// The caches are process-wide: a refresh one session asks for is what every
// session reads from then on. What a session already captured (its preset,
// its context sections) changes only for it, at its own /reload -- so a
// cache must not feed a live session's request directly; text read at its
// use (a compaction instruction, a command body) may follow the refresh.

#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/common/logger.hpp"

namespace minimal::agent {

// Which project's content the asking session sees, for a cache kept per
// project root. Empty: no project (global content only).
struct ReloadScope {
    std::filesystem::path project_root;
};

// What one refresh found, for the person who asked (and the server log; never
// the model). One short line per item, naming the thing as the person knows
// it ("skill 'deploy'", "/ship").
struct ReloadReport {
    // What now differs from before the refresh ("/ship re-read"). Empty:
    // nothing changed.
    std::vector<std::string> changed;
    // What the cache could not load and left out or kept as it was
    // ("skill 'deploy' not loaded: no description"): standing problems,
    // reported on every refresh until they are fixed, and not a change.
    std::vector<std::string> problems;
};

// Throws when the cache could not be refreshed at all; it then keeps what it
// had, and the message is shown as the cache's problem.
using ReloadFn = std::function<ReloadReport(const ReloadScope&)>;

class ReloadRegistry {
public:
    explicit ReloadRegistry(common::Logger& logger);
    ReloadRegistry(const ReloadRegistry&) = delete;
    ReloadRegistry& operator=(const ReloadRegistry&) = delete;

    // Attribution window, the loader's shape for every registry.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load, core wiring). `name` labels
    // the cache's lines in /reload's answer ("skills", "commands"). A refresh
    // registered outside an attribution window is attributed to "core". An
    // empty `reload` registers nothing.
    void Register(std::string name, ReloadFn reload);
    // Registration-time rollback for a plugin whose hook threw.
    void RemoveByAttribution(std::string plugin_name);
    // The names `plugin_name` registered, for the loader's summary.
    std::vector<std::string> OwnedBy(const std::string& plugin_name) const;

    struct Outcome {
        std::string name;
        ReloadReport report;
    };
    // Every cache's refresh, in registration order. A refresh that throws is
    // reported as its cache's problem; the others still run.
    std::vector<Outcome> ReloadAll(const ReloadScope& scope) const;

private:
    struct Entry {
        std::string plugin;
        std::string name;
        ReloadFn reload;
    };
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    common::Logger& logger_;
};

}  // namespace minimal::agent
