// minimal-server entry point.
//
// Startup ordering is load-bearing and must not be rearranged casually:
//   config load -> plugin load -> sanity check -> serve
// Providers and tools are plugin-registered, so "is there at least one usable
// provider?" cannot be answered before plugins are in. See ARCHITECTURE.md.

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <unistd.h>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/turn_gate.hpp"
#include "minimal/agent/stream_guard.hpp"
#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/agent/round_guard.hpp"
#include "minimal/agent/permission_gate_service.hpp"
#include "minimal/agent/live_settings.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/session_support.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/agent/child_sessions.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/bundled_assets.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/fd_hygiene.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/logging_setup.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/common/server_handover.hpp"
#include "minimal/config/config_bundle.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/provider_config_extensions.hpp"
#include "minimal/config/secrets.hpp"
#include "minimal/hooks/hook_dispatcher.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/rpc/catalog_watch.hpp"
#include "minimal/agent/hook_observer_bridge.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/llm/token_counter.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/plugins/name_resolution.hpp"
#include "minimal/plugins/plugin_config_endpoint.hpp"
#include "minimal/plugins/project_trust_endpoint.hpp"
#include "minimal/plugins/plugin_discovery.hpp"
#include "minimal/agent/host_registries.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/plugins/plugin_rpc.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/server_housekeeping.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/startup/policy.hpp"
#include "minimal/startup/config_migration.hpp"
#include "minimal/startup/sanity_check.hpp"
#include "minimal/startup/startup_deadline.hpp"
#include "minimal/sidecar/launch_context.hpp"
#include "minimal/common/atomic_write.hpp"
#include "plugin_cli.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace {

// ATOMIC, and only when the content actually changed.
//
// This is the user's plugin-enablement file and it was rewritten on EVERY start
// with a plain truncating ofstream -- so a crash, a full disk or a killed
// process during that write left it truncated, and the tree already had
// tools::write_file (same-directory temp, fsync, rename, mode preserved, added
// in §11.7) doing this correctly for model-written files. The operator's own
// config deserved at least what a tool call gets.
//
// Skipping the write when nothing changed is the other half: discovery usually
// finds exactly what the file already says, so the common case now touches
// nothing at all.
// Returns whether the file now holds `contents` (written, or already so).
bool WriteConfigIfChanged(const std::filesystem::path& path, const std::string& contents,
                          const std::string& previous) {
    if (contents == previous) return true;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto outcome = minimal::common::write_file(path, contents);
    if (!outcome.ok) {
        std::fprintf(stderr, "warning: could not update %s: %s\n", path.c_str(),
                     outcome.error.c_str());
        return false;
    }
    return true;
}

// The self-pipe behind SIGINT/SIGTERM (see main): the handler writes a byte,
// the watcher thread turns it into a graceful RequestShutdown. The write end's
// fd lives in a file-scope volatile so the handler needs no process state
// beyond it; both ends are O_CLOEXEC.
int shutdown_pipe_fds[2] = {-1, -1};
volatile sig_atomic_t shutdown_signal_fd = -1;

// Set while a byte written to the pipe will be read: from just before the
// bind (the watcher that reads it starts right after, and a byte waits for
// it) until the watcher has read one, or the frame leaves without starting
// it. Outside that, nothing reads the byte: plugin load, MCP spawns and the
// sanity check can take seconds (or hang) before it, teardown can after it,
// and a swallowed Ctrl+C leaves the operator with no way out. There the
// signal keeps its default action.
volatile sig_atomic_t shutdown_watcher_ready = 0;

// What the self-pipe carries: a signal's byte (OnShutdownSignal), or the
// wake the watcher's join writes to end a normal exit -- told apart so only a
// signal is reported as one.
constexpr char kSignalByte = 1;  // NOLINT(readability-magic-numbers): a tag, any distinct value
constexpr char kWakeByte = 2;    // NOLINT(readability-magic-numbers): a tag, any distinct value

void OnShutdownSignal(int signal_number) {
    const int saved_errno = errno;
    if (shutdown_watcher_ready == 0) {
        std::signal(signal_number, SIG_DFL);
        ::raise(signal_number);
    } else {
        const char byte = kSignalByte;
        const int fd = shutdown_signal_fd;
        if (fd >= 0) {
            const ssize_t ignored = ::write(fd, &byte, 1);
            (void)ignored;  // a full pipe means a shutdown is already queued
        }
    }
    errno = saved_errno;
}

}  // namespace

static int RunServer(int argc, char** argv) {
    // Process-wide, deliberate, and UNCONDITIONAL: the hook executor and the
    // MCP stdio shim both write payloads into pipes a child may close without
    // reading. The shim used to install this lazily -- on first stdio-MCP
    // initialization -- and the hook executor implicitly leaned on it, so
    // server survival depended on whether an unrelated subsystem had happened
    // to initialize. Children inherit SIG_IGN (the shim's comment already
    // documents that as the hosted-runtime trade); a script that wants
    // SIGPIPE semantics back can trap it.
    std::signal(SIGPIPE, SIG_IGN);

    // Before anything opens a descriptor: the soft limit a server inherits
    // (macOS: 256) does not cover a fan-out of sessions (fd_hygiene.hpp).
    const auto open_files = minimal::common::RaiseOpenFileLimit();

    // SIGINT/SIGTERM route through the same graceful shutdown the idle reaper
    // uses (RequestShutdown), so `kill` and Ctrl+C run TerminateAll, the
    // session_ended hooks and a clean database close instead of skipping all
    // of them. The handler itself does the only async-signal-safe thing --
    // write one byte to a self-pipe; a watcher thread reads it and drives the
    // shutdown machinery, which takes locks and must never run IN a handler.
    // (Caught dispositions reset to default on exec, so children are
    // unaffected -- unlike a process-wide blocked mask, which they would
    // inherit.) The pipe is close-on-exec for the same reason.
    if (::pipe(shutdown_pipe_fds) != 0) {
        std::perror("pipe");
        return 1;
    }
    for (int fd : shutdown_pipe_fds) {
        ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD) | FD_CLOEXEC);
    }
    // Assigned BEFORE the handlers are installed: OnShutdownSignal reads
    // shutdown_signal_fd, and a signal delivered between installing the
    // handler and this assignment would see it still at its initial -1 --
    // `if (fd >= 0)` then silently drops the shutdown byte, so the
    // operator's first Ctrl+C/kill appears to do nothing until a second one
    // arrives after the assignment.
    shutdown_signal_fd = shutdown_pipe_fds[1];
    std::signal(SIGINT, OnShutdownSignal);
    std::signal(SIGTERM, OnShutdownSignal);

    std::filesystem::path socket_path = minimal::common::DefaultSocketPath();
    // --check: start up through config, plugin load, the sanity check and the
    // preset registry, then exit -- 0 when the config and plugins would serve,
    // 1 when not. Read-only: it writes no file (logging goes to the console
    // only) and takes no lock a running server holds (plugins.db, the session
    // database), so it answers beside a live server. The session database is
    // looked at read-only instead (startup::CheckSessionDatabase); the plugin
    // store is not opened.
    bool check_only = false;
    // --migrate-config [--dry-run]: rewrite the config dir from the category
    // permission model to the per-plugin one, and from the shapes earlier
    // releases read (opencode's among them) to the native ones
    // (startup/config_migration.hpp), after plugin load -- the plugins' specs
    // are what it migrates onto.
    bool migrate_config = false;
    bool dry_run = false;
    // The spawning client's liveness pipe (--spawn-status-fd), or -1.
    int spawner_pipe_fd = -1;
    for (int i = 1; i < argc; ++i) {
        // A next word that is a flag is not a path: `--listen --check` would
        // otherwise start a server on a socket named "--check".
        if (std::strcmp(argv[i], "--listen") == 0 && i + 1 < argc &&
            std::strncmp(argv[i + 1], "--", 2) != 0) {
            socket_path = argv[++i];
        } else if (std::strcmp(argv[i], "--check") == 0) {
            check_only = true;
        } else if (std::strcmp(argv[i], "--migrate-config") == 0) {
            migrate_config = true;
        } else if (std::strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        } else if (std::strcmp(argv[i], "--spawn-status-fd") == 0 && i + 1 < argc) {
            // The auto-spawning client's liveness pipe (server_spawn.cpp):
            // held open, never written, so the client sees EOF the moment this
            // process exits -- a startup failure is reported at once instead
            // of after the reachability timeout. CLOEXEC so no child the
            // server or a plugin spawns keeps it open past our exit.
            // A number, or the flag is refused: atoi read "x" as 0 and the
            // client's pipe was then never marked.
            char* end = nullptr;
            const long fd = std::strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || fd < 0 || fd > INT_MAX) {
                std::fprintf(stderr, "minimal-server: --spawn-status-fd needs a descriptor number\n");
                return 2;
            }
            if (fd > STDERR_FILENO) {
                const int as_int = static_cast<int>(fd);
                ::fcntl(as_int, F_SETFD, ::fcntl(as_int, F_GETFD) | FD_CLOEXEC);
                spawner_pipe_fd = as_int;
            }
        } else if (std::strcmp(argv[i], "--version") == 0) {
            std::printf("minimal-server %s\n", minimal::common::Version());
            return 0;
        } else if (std::strcmp(argv[i], "--listen") == 0) {
            std::fprintf(stderr, "minimal-server: --listen needs a socket path\n");
            return 2;
        } else if (std::strcmp(argv[i], "--spawn-status-fd") == 0) {
            std::fprintf(stderr, "minimal-server: --spawn-status-fd needs a descriptor number\n");
            return 2;
        } else {
            // A typo'd flag must not silently start the server on the default
            // socket (--listen mistyped means a second server nobody addressed).
            std::fprintf(stderr,
                         "minimal-server: unknown argument '%s' (known: --listen <path>, --check, "
                         "--migrate-config [--dry-run], "
                         "--spawn-status-fd <fd>, --version)\n",
                         argv[i]);
            return 2;
        }
    }
    // --check writes nothing; --migrate-config (without --dry-run) rewrites
    // the config dir. Together one of them would be broken: refused.
    if (check_only && migrate_config) {
        std::fprintf(stderr, "minimal-server: --check and --migrate-config are separate runs "
                             "(--migrate-config --dry-run shows what a migration would write)\n");
        return 2;
    }
    // --dry-run qualifies a migration; alone it would start serving -- the one
    // thing a caller asking for a dry run cannot mean.
    if (dry_run && !migrate_config) {
        std::fprintf(stderr, "minimal-server: --dry-run goes with --migrate-config "
                             "(--migrate-config --dry-run shows what a migration would write)\n");
        return 2;
    }

    // This server's identity for every process a session starts
    // (MINIMAL_SERVER): a `minimal` launched from one links its session only
    // when it talks to the same server. Absolute, before anything can spawn.
    {
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(socket_path, ec);
        minimal::sidecar::SetServerIdentity(
            (ec ? socket_path : absolute.lexically_normal()).string());
    }

    // Armed before the first step that can hang (config, plugin load, the
    // sanity check); disarmed once listening, or by any return before it.
    minimal::startup::StartupDeadline startup_deadline(minimal::startup::kStartupDeadline);

    const auto config_dir = minimal::common::ConfigDir();

    std::printf("minimal-server %s\n", minimal::common::Version());
    std::printf("  abi tag:    %s\n", minimal::common::AbiTag());
    std::printf("  config dir: %s\n", config_dir.c_str());
    std::printf("  data dir:   %s\n", minimal::common::DataDir().c_str());

    // --- Stage 1: config -----------------------------------------------------
    // Nothing is seeded here. `cmake --install` populates the config dir (see
    // cmake/SeedConfig.cmake); by the time the server runs, those files are the
    // user's and this process only reads them.
    const auto plugins_json = config_dir / "plugins.json";
    // ReadFileOrEmpty can throw (an oversize or unreadable file) ahead of the
    // first try/catch in this function -- uncaught here, that aborts the
    // process with no diagnostic at all, before even the version banner
    // above's config/data dir lines print. Folded into the same malformed-file
    // path ParsePluginConfig already has: both are "plugins.json could not be
    // used as written", and the existing warning plus skip-the-rewrite
    // discipline below is the right response to either.
    minimal::plugins::PluginConfig plugin_config;
    std::string plugins_json_before;
    try {
        plugins_json_before = minimal::common::ReadFileOrEmpty(plugins_json);
        plugin_config = minimal::plugins::ParsePluginConfig(plugins_json_before);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "minimal: warning: cannot read %s: %s\n", plugins_json.c_str(),
                     e.what());
        plugin_config.malformed = true;
    }
    // A malformed file degrades to an empty config; silently rewriting the
    // user's bytes over that default at stage 2 would destroy every enablement
    // decision and per-plugin config in a file they are explicitly invited to
    // edit. Warn now and skip the rewrite below -- the client host applies the
    // same discipline (tui_bootstrap.cpp).
    // A plugins.json that cannot be used as written -- malformed, or an entry
    // with a typo -- is FATAL (reported by the sanity check at stage 3), and
    // no plugin loads in the meantime: degrading it to the discovery defaults
    // would silently re-enable a plugin the user disabled. Never rewritten.
    std::vector<std::string> plugin_config_problems = plugin_config.problems;
    if (plugin_config.malformed) {
        plugin_config_problems.insert(plugin_config_problems.begin(),
                                      "plugins.json: invalid JSON or not an object; it was not "
                                      "rewritten and no plugin was loaded");
    }

    // settings.json, read ONCE, here: the logging setup and project trust
    // below need it before plugin load, and stage 3's bundle carries this
    // same parse on (LoadRestOfConfigBundle). A file that fails to load
    // leaves defaults here -- logging and trust fall back exactly as if it
    // were absent -- and its config_parse Fatal aborts startup at stage 3,
    // before anything serves on those defaults.
    minimal::config::ConfigBundle bundle = minimal::config::LoadSettingsBundle(config_dir);
    const minimal::config::SettingsConfig* settings_preload =
        bundle.settings_loaded ? &bundle.settings : nullptr;

    // LOGGING FIRST: ahead of plugin load (the first thing with anything to
    // say) and while no other thread logs, per ConfigureLogging's contract --
    // the startup deadline's thread is already up, but it writes its one
    // line with write(2), never through the logger.
    {
        minimal::common::LoggingOptions logging;
        if (settings_preload != nullptr) {
            logging.level = settings_preload->logging.level;
            logging.path = settings_preload->logging.path;
            logging.max_size_mb = settings_preload->logging.max_size_mb;
            logging.max_files = settings_preload->logging.max_files;
        }
        if (check_only || dry_run) {
            // Console only: --check and a dry run write no file -- not even
            // beside a live server's log, which they would share and could
            // rotate.
            logging.path.clear();
        } else if (logging.path.empty()) {
            // The documented home is the DATA dir, beside session_db_path --
            // not the config dir, which is for things the user edits.
            logging.path = (minimal::common::DataDir() / "minimal.log").string();
        } else if (std::filesystem::path(logging.path).is_relative()) {
            // A relative logging.path resolved against the cwd -- which for
            // an auto-spawned server is "/" (SpawnDetached chdir's there),
            // landing the log at /<name>. Anchor it to the data dir instead.
            logging.path = (minimal::common::DataDir() / logging.path).string();
        }
        if (const auto problem = minimal::common::ConfigureLogging(logging); !problem.empty()) {
            std::fprintf(stderr, "warning: %s\n", problem.c_str());
        }
        std::printf("  log file:   %s\n", check_only ? "(none: --check)"
                                        : dry_run  ? "(none: --dry-run)"
                                                   : logging.path.c_str());
    }

    // Which project directories may supply their own agents, skills and commands
    // (settings.json project_local.mode; `/trust-directory` grants). Built before
    // anything consults a project root, and handed to every consumer below.
    minimal::config::ProjectTrust project_trust(
        config_dir / "trusted_projects.json",
        settings_preload != nullptr ? settings_preload->project_local.mode
                         : minimal::config::ProjectLocalMode::kTrusted);

    // --- Stage 2: plugins ----------------------------------------------------
    const auto bundled_dir = minimal::plugins::BundledPluginDir();
    const auto user_dir = config_dir / "plugins";
    std::printf("  plugin dir: %s\n\n", bundled_dir.c_str());

    std::vector<minimal::plugins::PluginCandidate> candidates;
    if (plugin_config_problems.empty()) {
        candidates = minimal::plugins::DiscoverPlugins(
            bundled_dir, user_dir, plugin_config,
            config_dir / minimal::common::kPluginConfigDirName);
        // Discovery itself can find a problem (an entry whose provenance is
        // ambiguous); the same rule applies.
        for (const auto& problem : plugin_config.problems) plugin_config_problems.push_back(problem);
        if (!plugin_config_problems.empty()) candidates.clear();
    }

    // Persist anything newly discovered, so its enablement is user-editable.
    // Skipped on any problem: writing a degraded default back would erase the
    // user's actual config. And under --check, which only reads -- and under
    // --migrate-config, which rewrites plugins.json itself: retiring a
    // renamed bundled plugin's entry here would lose the choice the migration
    // is about to carry over to the new name.
    if (plugin_config_problems.empty() && !check_only && !migrate_config) {
        const bool written = WriteConfigIfChanged(
            plugins_json, minimal::plugins::SerializePluginConfig(plugin_config),
            plugins_json_before);
        // Said once, and only when written: the entries are gone from the
        // file after this write, and still there when it failed.
        if (written) {
            for (const auto& file : plugin_config.retired) {
                std::printf("  note: plugins.json: dropped the entry for bundled plugin %s, "
                            "which this release no longer ships\n",
                            file.c_str());
            }
        }
    }

    // Per-plugin persistent KV storage. DECLARED BEFORE every registry that can
    // hold plugin-registered objects (tools, commands, services, ...) on
    // purpose: reverse-order destruction frees later declarations FIRST, so
    // from here it is destroyed LAST -- after the registries' own destructors
    // (flushes, observer drains) are done with anything that references
    // plugin-owned state. Declared after the registries, it was freed before
    // them -- the one teardown ordering the "process lifetime, like the
    // registries" contract got backwards.
    // The spawn lock an exiting server takes (common/server_handover.hpp),
    // opened once serving starts. Declared before the stores so it is let go
    // after them -- in effect when the process exits: a client turned away
    // as draining waits on it, and the next server must not open the stores
    // before this one has closed them.
    std::optional<minimal::common::SpawnLock> exit_lock;
    std::unique_ptr<minimal::plugins::PluginStorage> plugin_storage;
    minimal::tools::ToolRegistry tools;
    minimal::llm::ProviderFactoryRegistry providers;
    minimal::commands::CommandRegistry commands;
    // Applied at registration, BEFORE the collision check below, so aliasing is
    // itself a way to resolve a collision rather than only a way to avoid one.
    commands.SetAliases({plugin_config.aliases.begin(), plugin_config.aliases.end()});
    // The hook mechanism (track O). Owns the point registry -- the harness's
    // nine conversation-path points are registered in its constructor,
    // reserved before any plugin loads -- and, after Configure below, the
    // hooks.json action map. One object, deliberately: registration and
    // dispatch are the two halves of the same seam, and a HookPoint handle a
    // plugin captured at load must reach the dispatch surface without a second
    // indirection.
    //
    // Declared BEFORE `observers` so reverse destruction leaves it standing
    // while the registry drains: the bridge registered below holds a
    // HookDispatcher&, and a pending bridge task must never EmitAsync on an
    // already-destroyed dispatcher.
    minimal::hooks::HookDispatcher hook_dispatcher(minimal::common::DefaultLogger());
    minimal::agent::SessionObserverRegistry observers(minimal::common::DefaultLogger());
    // The observer-to-hook bridge. NOTE on ordering: the old comment claimed
    // "registered FIRST so a user's hook action runs before plugin observers"
    // -- but the bridge converts events onto EmitAsync, which only ENQUEUES
    // onto the dispatcher's own thread, while plugin observers run inline in
    // the registry. No registration order can guarantee script execution
    // lands first; a full hook queue drops the emission entirely. The
    // registration order is therefore merely conventional. It converts
    // session_created/session_ended/post_tool_use/stop onto their EmitAsync
    // points -- the observe-only hook points need no dispatch machinery of
    // their own, by design.
    observers.Register(std::make_shared<minimal::hooks::HookObserverBridge>(hook_dispatcher));
    minimal::agent::MentionResolverRegistry mention_resolvers(minimal::common::DefaultLogger());
    // Additive across plugins: sections pre-filled into each session's system
    // context (context_contributor.hpp). Configured from settings.json below,
    // once settings are parsed; asked per session by the SessionRegistry.
    minimal::agent::ContextContributorRegistry context_contributors(
        minimal::common::DefaultLogger());
    // Additive across plugins: prompt vetoes at turn start (turn_gate.hpp).
    minimal::agent::TurnGateRegistry turn_gates(minimal::common::DefaultLogger());
    // Additive across plugins: watchers that may cut a streaming response off
    // (stream_guard.hpp).
    minimal::agent::StreamGuardRegistry stream_guards(minimal::common::DefaultLogger());
    // Additive across plugins: vetoes on each provider request (round_gate.hpp).
    minimal::agent::RoundGateRegistry round_gates(minimal::common::DefaultLogger());
    // Additive across plugins: watchers that may stop a turn between tool
    // rounds (round_guard.hpp).
    minimal::agent::RoundGuardRegistry round_guards(minimal::common::DefaultLogger());
    // Caches of prompt content plugins hold past its use: refreshed at every
    // session start and by /reload (reload_registry.hpp).
    minimal::agent::ReloadRegistry reloadables(minimal::common::DefaultLogger());
    // Additive across plugins: each may contribute one advisor keyed by its
    // name; settings.json's "permissions.advisor" selects one. An empty registry is the
    // default -- every Ask reaches the human.
    minimal::tools::PermissionAdvisorRegistry permission_advisors;
    // One per plugin, keyed by the plugin's name: the permission model for
    // the tools that plugin registered (tools/permission_model.hpp). Bound to
    // every resolved preset's slices; the sanity check refuses a model that
    // claims another plugin's tool.
    minimal::tools::PermissionModelRegistry permission_models;
    // Dynamic tool sources, keyed by source name (tools/tool_source.hpp): a
    // preset names their members in its plugin's options, and sessions
    // activate its members.
    minimal::tools::ToolSourceRegistry tool_sources;
    // Additive across plugins, keyed by the provider kind string: a backend can
    // be asked to LIST its models ("discover": true in providers.json), fetched
    // lazily at first resolve and never written back to the file.
    minimal::llm::ModelCatalogRegistry model_catalogs;
    // Enrichment defaults (docs/EXTENSIBILITY.md §2.7): a metadata catalog
    // plugin fills missing context windows, output caps and effort ladders
    // for models the config already addresses -- automatically, no per-entry
    // opt-in; providers.json "metadata": false declines per entry. A second
    // registry beside model_catalogs because that one's kind slots are the
    // listing catalogs' (one catalog per backend kind, first-wins) and an
    // enrichment source serves several backends at once.
    minimal::llm::MetadataCatalogRegistry metadata_catalogs;
    // Additive across plugins, keyed by the SAME provider kind string: the
    // wire-shape a backend wants for one "@effort" variant (relocated out of
    // core -- ARCHITECTURE.md, "Core vs. plugin surface"). An unregistered
    // kind is not degraded state -- it is the ordinary case for every backend
    // that needs no per-kind table of its own (see variant_params.hpp).
    minimal::llm::VariantParamsRegistry variant_params;
    // Input-token counters by name (token_counter.hpp): every one a plugin's,
    // the bytes-per-token guess included; settings.json tokens.counter and
    // providers.json token_counter pick among them.
    minimal::llm::TokenCounterRegistry token_counters;
    // S4: additive across plugins, keyed by name -- compaction.compaction_strategy
    // selects one, with agent-preset frontmatter overriding per preset. Core's
    // own "summarize" is registered directly here, BEFORE plugin load, so the
    // default path is never plugin-dependent; plugins add kinds ("structured",
    // compaction-structured), they do not replace it.
    minimal::agent::CompactionStrategyRegistry compaction_strategies;
    compaction_strategies.Register("summarize", minimal::agent::MakeSummarizeCompactionStrategy());
    // The sanctioned cross-plugin channel (pull; SessionObserver is push).
    // Additive: many plugins may each provide services, and a duplicate name is
    // fatal at startup via the name resolution below. Also handed to every
    // plugin as the consumer side, through PluginRegistrationContext.
    minimal::plugins::ServiceRegistry services;
    // providers.json translators plugins add (provider-openai's and
    // provider-anthropic's entry checks).
    minimal::config::ProviderConfigExtensions provider_config_extensions;
    // Per-preset tool definitions and prompt appendices plugins add (skills).
    minimal::agent::PresetExtensionRegistry preset_extensions;

    // Per-plugin persistent KV storage, constructed BEFORE plugin load: the
    // pointer rides PluginRegistrationContext into every registration hook.
    // Declared above, before the registries -- see the destruction-ordering
    // note there. Open failure
    // is fatal -- a plugin store a newer binary wrote must not be silently
    // rebuilt over -- and there is no degraded harness to serve anyway, since
    // bundled plugins may depend on the seam.
    const auto plugin_data_root = minimal::common::DataDir() / "plugins";
    // --migrate-config rewrites config files and never touches plugin data,
    // and --check only reads: no store for either, so a server already
    // running (it holds the store's lock) blocks neither. Plugins degrade
    // without one, as they do on any host without the seam.
    try {
        if (!migrate_config && !check_only) {
            plugin_storage = std::make_unique<minimal::plugins::PluginStorage>(
                minimal::common::DataDir() / "plugins.db");
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "\nplugin storage error: %s\n", e.what());
        return 1;
    }

    // The core-provided support service (the one pull seam a session-lifecycle
    // plugin cannot do without: transcript reads, the session's own provider,
    // and rename-and-notify). Constructed and Provided BEFORE Seal so the
    // startup collision scan sees the name -- a plugin registering
    // "core.session_support" is a diagnosed fatal duplicate, not a silent
    // shadow. Its dependencies are serve-stage objects, so the actual wiring
    // happens in stage 4 via Wire(); nothing can call through the unwired
    // service because the RPC server is not listening yet.
    minimal::agent::SessionSupport session_support(minimal::common::DefaultLogger());
    services.Provide(minimal::agent::kSessionSupportServiceName, &session_support);

    // The second core-provided service: the signal router, Provided as
    // core.signals (the interface is SignalService; the router implements it).
    // Same LATE WIRING shape as session_support: the object exists now (it has
    // no dependencies at construction) so the collision scan sees the name,
    // while its channel registry fills in after the sanity check parses
    // channels.json -- still before serving, hence before any Find(). The
    // bundled message_session tool is the first consumer; any plugin producer
    // (timers, file watchers) would Find the same seam.
    minimal::agent::SignalRouter signal_router;
    services.Provide(minimal::agent::kSignalServiceName, &signal_router);
    // core.child_sessions: a plugin starts a child session (the subagents
    // plugin's spawn_subagent). Late-wired like session_support, once the
    // registry exists; no tool runs before serving starts.
    minimal::agent::ChildSessions child_sessions(minimal::common::DefaultLogger());
    services.Provide(minimal::agent::kChildSessionServiceName,
                     static_cast<minimal::agent::ChildSessionService*>(&child_sessions));
    // core.project_trust: may a root's own content load? Asked by plugins that
    // load project-local files (skills, commands-md) before they do.
    // core.permission_gate: plugins gate their own non-tool subjects per
    // session. Wired to the session registry once serving starts.
    minimal::agent::SessionPermissionGate permission_gate;
    services.Provide(minimal::agent::kPermissionGateServiceName,
                     static_cast<minimal::agent::PermissionGateService*>(&permission_gate));
    services.Provide(minimal::config::kProjectTrustServiceName,
                     static_cast<minimal::config::ProjectTrustQuery*>(&project_trust));
    // core.secrets: binds "env:"/"secret:" key references for plugins that
    // send a credential (memory embeddings, web search).
    minimal::config::SecretResolver secret_resolver(minimal::config::SecretStorePath());
    services.Provide(minimal::config::kSecretsServiceName, &secret_resolver);
    // core.pending_tasks: background work -- core's and plugins' -- holds the
    // server up while it runs (the idle exit reads it; shutdown cancels it).
    // Provided before the plugins load, so a registration hook can begin a
    // task before the server listens.
    minimal::lifetime::PendingTasks pending_tasks;
    services.Provide(minimal::lifetime::kPendingTaskServiceName,
                     static_cast<minimal::lifetime::PendingTaskService*>(&pending_tasks));

    // The tools slice of settings.json is forwarded verbatim to every plugin;
    // core imposes no schema on it. Falls back to {} exactly as if
    // settings.json were absent when the stage-1 preload above failed --
    // a missing or malformed settings.json must not stop plugins from
    // loading, the startup sanity check is what will report it.

    // Every registry above, handed as one bundle to each consumer: the loader
    // here, and the session registry and RPC service at serve stage.
    const minimal::plugins::HostRegistries registries{
        .tools = &tools,
        .providers = &providers,
        .commands = &commands,
        .observers = &observers,
        .permission_advisors = &permission_advisors,
        .permission_models = &permission_models,
        .tool_sources = &tool_sources,
        .model_catalogs = &model_catalogs,
        .metadata_catalogs = &metadata_catalogs,
        .variant_params = &variant_params,
        .token_counters = &token_counters,
        .compaction_strategies = &compaction_strategies,
        .context_contributors = &context_contributors,
        .mention_resolvers = &mention_resolvers,
        .services = &services,
        .hooks = &hook_dispatcher,
        .provider_config = &provider_config_extensions,
        .preset_extensions = &preset_extensions,
        .turn_gates = &turn_gates,
        .stream_guards = &stream_guards,
        .round_gates = &round_gates,
        .round_guards = &round_guards,
        .reloadables = &reloadables,
    };
    minimal::plugins::PluginLoader loader(registries, plugin_storage.get(),
                                          plugin_data_root);
    // From here every exit -- the early ones (--check, a Fatal, a failed
    // bind) and a throw out of the load itself (the plugins it had loaded
    // keep running) included -- stops the plugins' threads and drains the
    // observers while the host objects declared above them (storage,
    // services, the registries) still stand. An early return calls it FIRST (`return
    // plugin_teardown.Exit(1)`): objects declared after this guard -- the
    // core endpoints in `services`, the session database, the preset and
    // session registries -- are destroyed before the guard's destructor runs,
    // and plugin threads must not outlive them; a throw past them is
    // StopPluginsOnUnwind's. The normal exit below does this explicitly,
    // earlier and in its own order; every call is idempotent.
    struct PluginTeardown {
        minimal::plugins::PluginLoader& loader;
        minimal::lifetime::PendingTasks& tasks;
        // What must end before the plugins do, set while it exists (the
        // catalog watch, whose passes ask the plugins' metadata catalogs).
        std::function<void()> before_plugins_stop;
        // Set while the session registry exists: its sessions end before the
        // plugins stop, as on the normal exit -- a plugin's shutdown is
        // promised that every session has ended (tools-bash waits there for
        // its watchers, which stop only once their sessions are gone).
        minimal::agent::SessionRegistry* sessions = nullptr;
        int Exit(int code) {
            tasks.CancelAll();  // work a registration hook began stops first
            if (before_plugins_stop) before_plugins_stop();
            if (sessions != nullptr) {
                sessions->StopReaper();
                sessions->TerminateAll();
            }
            loader.ShutdownAll();  // the observers drain and go first (ShutdownAll)
            return code;
        }
        ~PluginTeardown() { (void)Exit(0); }
    } plugin_teardown{loader, pending_tasks, {}};
    const auto records = loader.LoadAll(candidates);
    // providers.json is read after this: an entry whose backend no loaded
    // plugin registers is left out of it, not a parse error.
    provider_config_extensions.SetLoadedBackends(providers.kinds());
    // A throw unwinds this frame in reverse: everything declared after the
    // guard above is destroyed before its destructor runs, while plugin
    // threads still reach it. So each host object a plugin can reach is
    // followed by one of these, which stops the plugins first on an unwind
    // through it (Exit is idempotent; a normal exit passes them untouched).
    struct StopPluginsOnUnwind {
        PluginTeardown& teardown;
        int unwinding = std::uncaught_exceptions();
        ~StopPluginsOnUnwind() {
            if (std::uncaught_exceptions() > unwinding) (void)teardown.Exit(1);
        }
    };
    if (migrate_config) {
        // The permission migration carries each rule onto the plugin that
        // now governs it: with no plugin loaded (a broken plugins.json, every
        // plugin failing) it would drop every rule as governing nothing. It
        // is skipped then, with what the loader found; every conversion that
        // needs no plugin still runs. What is skipped is the report's note
        // (MigrateConfig says it, once); here only what the loader found.
        const bool any_loaded = std::any_of(records.begin(), records.end(),
                                            [](const auto& record) { return record.ok(); });
        if (!any_loaded) {
            std::fprintf(stderr, "warning: no plugin loaded:\n");
            for (const auto& problem : plugin_config_problems) {
                std::fprintf(stderr, "  %s\n", problem.c_str());
            }
            std::fprintf(stderr, "plugins (%zu discovered):\n", records.size());
            for (const auto& record : records) {
                std::fprintf(stderr, "  %-18s %-12s %s\n",
                             record.name.empty() ? record.file.filename().c_str()
                                                 : record.name.c_str(),
                             std::string(minimal::plugins::ToString(record.status)).c_str(),
                             record.error.c_str());
            }
        }
        // The working directory's project is reported on, never rewritten.
        std::error_code cwd_error;
        const auto project_root = std::filesystem::current_path(cwd_error);
        const auto report = minimal::startup::MigrateConfig(
            config_dir, permission_models, dry_run,
            cwd_error ? std::filesystem::path() : project_root,
            {.plugins_loaded = any_loaded,
             .bundled_client_plugin_dir = minimal::common::BundledClientPluginDir(),
             .tools_by_plugin = tools.PermissionKeysByPlugin()});
        for (const auto& [path, text] : report.files) {
            std::printf("%s %s\n", dry_run ? "would write" : "wrote", path.c_str());
            if (dry_run) std::printf("%s\n", text.c_str());
        }
        for (const auto& note : report.notes) std::printf("note: %s\n", note.c_str());
        for (const auto& error : report.errors) std::fprintf(stderr, "error: %s\n", error.c_str());
        if (report.files.empty() && report.errors.empty() && report.notes.empty()) {
            std::printf("nothing to migrate in %s\n", config_dir.c_str());
        }
        return report.errors.empty() ? 0 : 1;
    }
    // Plugins that load project-local content (commands-md) report it for the
    // trust prompt. The loader is declared after project_trust, so it is gone
    // first -- but only after every session (the sole Inspect callers) ended.
    project_trust.SetContentProvider(&loader);
    // Plugin configuration for the running server (`/config`, `minimal plugin`
    // after an edit): core's, because it needs every plugin's record and the
    // config each one registered with. Provided after the plugins, so no
    // plugin can claim the name.
    // A disable must leave providers.json's models a backend: what they use,
    // re-read when asked (the file may have changed since startup).
    const auto backends_in_use = [&config_dir, &variant_params, &provider_config_extensions] {
        std::set<std::string> used;
        try {
            const auto providers = minimal::config::LoadProvidersConfig(
                config_dir / "providers.json", minimal::config::MakeVariantParamsHook(&variant_params),
                &provider_config_extensions);
            for (const auto& ref_text : providers.ModelRefs()) {
                const auto ref = minimal::common::SplitModelRef(ref_text);
                if (!ref) continue;
                if (const auto model = providers.Resolve(*ref)) used.insert(model->backend);
            }
            for (const auto& [name, entry] : providers.provider_entries()) {
                if (entry.discover) used.insert(entry.backend);
            }
        } catch (const std::exception&) {
            // Unreadable: nothing to protect that the startup check would not
            // already refuse.
        }
        return used;
    };
    // Core files edited beside the plugins': settings.json, so the advisor
    // a plugin provides can be selected where the plugin is enabled.
    //
    // Its live fields (the default agent and model) go to the preset
    // registry, which does not exist yet: the endpoint calls through this
    // slot, filled once the registry and the catalog watch are up and
    // emptied before they go -- under its lock, so a call in flight on an
    // RPC thread finishes first and none starts after. A save before then
    // waits for a restart.
    struct SettingsReconfigureSlot {
        std::mutex mu;
        std::function<bool(const nlohmann::json&, std::string&)> apply;
    };
    auto settings_reconfigure = std::make_shared<SettingsReconfigureSlot>();
    std::vector<minimal::plugins::CoreConfigFile> core_config_files;
    core_config_files.push_back({
        .name = "settings.json",
        .path = config_dir / "settings.json",
        .schema = minimal::config::DescribeSettingsConfig(),
        .validate = minimal::config::ValidateSettingsConfig,
        .plugin_choices = {{"permissions.advisor", "advisor"}},
        .reconfigure =
            [settings_reconfigure](const nlohmann::json& file, std::string& error) {
                std::lock_guard<std::mutex> lock(settings_reconfigure->mu);
                if (!settings_reconfigure->apply) {
                    error = "the server is not running sessions";
                    return false;
                }
                return settings_reconfigure->apply(file, error);
            },
    });
    // Every plugins.d file's "permissions" member: the plugin's spec (or
    // model) supplies its form field and its check.
    minimal::plugins::PermissionsField permissions_field{
        .describe =
            [&permission_models](const std::string& plugin) -> nlohmann::json {
                if (const auto* spec = permission_models.FindSpec(plugin)) {
                    return minimal::tools::DescribeStandardSlice(*spec);
                }
                if (const auto* model = permission_models.FindEntry(plugin)) {
                    return (*model)->DescribeSlice();
                }
                return nullptr;
            },
        .validate =
            [&permission_models](const std::string& plugin,
                                 const nlohmann::json& slice) -> std::string {
                try {
                    if (const auto* spec = permission_models.FindSpec(plugin)) {
                        (void)minimal::tools::ParseStandardSlice(*spec, slice, "permissions");
                    } else if (const auto* model = permission_models.FindEntry(plugin)) {
                        (void)(*model)->BuildLayer(slice, nullptr, true);
                    }
                } catch (const std::exception& e) {
                    return e.what();
                }
                return {};
            },
    };
    minimal::plugins::PluginConfigEndpoint plugin_config_endpoint(
        config_dir, records, candidates, backends_in_use, &services, std::move(core_config_files),
        std::move(permissions_field));
    StopPluginsOnUnwind stop_before_config_endpoint{plugin_teardown};
    services.Provide(minimal::plugins::PluginEndpointServiceName(
                         minimal::plugins::kPluginConfigEndpointName),
                     &plugin_config_endpoint);
    // The TUI's startup question ("trust this directory?") reads and records
    // the operator's answer here.
    minimal::plugins::ProjectTrustEndpoint project_trust_endpoint(project_trust);
    StopPluginsOnUnwind stop_before_trust_endpoint{plugin_teardown};
    services.Provide(minimal::plugins::PluginEndpointServiceName(
                         minimal::plugins::kProjectTrustEndpointName),
                     &project_trust_endpoint);
    // The load thread is the only writer; from here the map is read-only, which
    // is what makes unguarded Find from session workers and the command pool
    // safe. A runtime Provide is logged and ignored (the registry's own rule).
    services.Seal();

    // The project-scoped half of the /-command catalog (docs/COMMANDS_HOWTO.md
    // §2): unlike `commands` above, this is never populated here -- there is
    // no project root at startup -- only handed the now-fully-loaded `loader`
    // so it can ask each plugin's optional per-root hook later, lazily, once
    // a session names a real one.
    minimal::commands::ProjectCommandSource project_commands(loader, &project_trust);
    StopPluginsOnUnwind stop_before_project_commands{plugin_teardown};

    std::printf("plugins (%zu discovered):\n", records.size());
    for (const auto& record : records) {
        std::printf("  %-18s %-12s %s\n",
                    record.name.empty() ? record.file.filename().c_str() : record.name.c_str(),
                    std::string(minimal::plugins::ToString(record.status)).c_str(),
                    record.error.c_str());
        for (const auto& [label, names] : record.registered) {
            for (const auto& name : names) {
                std::printf("      %-8s %s\n", label.c_str(), name.c_str());
            }
        }
    }

    std::printf("\nregistered: %zu tool(s), %zu provider kind(s)\n", tools.size(),
                providers.kinds().size());

    // --- Stage 3: sanity check -------------------------------------------------
    // Aliases apply at registration, before collision checking: a tool whose
    // "plugin.original_name" has an entry in plugins.json aliases is
    // served under its surface name, and permission keys / preset tools keep
    // referencing the non-alias name (ARCHITECTURE.md, "Name collisions and
    // aliases").
    tools.ApplyAliases(plugin_config.aliases);
    // Commands alias at REGISTRATION rather than in a second pass: a tool has to
    // be re-keyed and wrapped so spec() advertises its surface name, which cannot
    // happen until every registration is in, whereas a command's Name() IS its
    // surface. Same rule, different amount of machinery to enforce it.
    // Compaction strategies' request tools ride every request beside the
    // registry's tools: claimed in the same namespace, so sharing a name with
    // a registered tool is a fatal collision, not a shadowed duplicate.
    std::vector<minimal::plugins::DeclaredToolName> strategy_tool_names;
    for (auto& [plugin, name] : compaction_strategies.RequestToolOwners()) {
        strategy_tool_names.push_back({std::move(plugin), std::move(name)});
    }
    auto name_resolution = minimal::plugins::ResolveRegistrationNames(
        tools, plugin_config.aliases, &commands, &services, &hook_dispatcher,
        strategy_tool_names);
    // A plugin's replaceable command set applies its own aliases at each
    // rescan: an alias key of its plugin names a command that may come with
    // a later one (a file not written yet), so it is not reported dangling.
    std::erase_if(name_resolution.dangling_aliases, [&commands](const std::string& key) {
        return std::any_of(commands.replaceable().begin(), commands.replaceable().end(),
                           [&key](const auto& set) {
                               return key.rfind(set->plugin() + ".", 0) == 0;
                           });
    });
    tools.SetPermissionKeys(name_resolution.permission_keys);

    // Every config file, loaded once; what failed to load is already a
    // problem. Then the linter: every problem surfaces at once, a single Fatal
    // aborts startup, warnings degrade and continue.
    minimal::config::LoadRestOfConfigBundle(
        bundle, config_dir, minimal::config::MakeVariantParamsHook(&variant_params),
        &provider_config_extensions);
    std::vector<minimal::config::CheckResult> check_results = bundle.problems;
    for (const auto& problem : plugin_config_problems) {
        check_results.push_back({minimal::config::CheckSeverity::Fatal, "config_parse", problem});
    }
    {
        minimal::startup::StartupSanityCheck sanity(
            bundle, minimal::startup::SanityCheckInputs{config_dir, records, plugin_config,
                                                        std::move(name_resolution), registries,
                                                        loader.OperatorPermissionSlices()});
        auto validation = sanity.RunAll();
        check_results.insert(check_results.end(), std::make_move_iterator(validation.begin()),
                             std::make_move_iterator(validation.end()));
    }
    // What each loaded plugin finds in its own config (an unresolvable model
    // reference, a limit past what it is meant for), as warnings beside
    // core's. Its model references resolve against the providers just
    // loaded: no session registry exists yet.
    std::optional<minimal::agent::ProviderResolver> startup_models;
    // core.session_support hands plugins this resolver until the reset below.
    StopPluginsOnUnwind stop_before_startup_models{plugin_teardown};
    if (bundle.providers_loaded) {
        startup_models.emplace(bundle.providers, providers, minimal::common::DefaultLogger());
        session_support.ResolveModelsBeforeWire(&*startup_models);
    }
    {
        auto findings = minimal::plugins::StartupConfigChecks(records, candidates, &services);
        check_results.insert(check_results.end(), std::make_move_iterator(findings.begin()),
                             std::make_move_iterator(findings.end()));
    }
    session_support.ResolveModelsBeforeWire(nullptr);
    // Gone before the providers config it borrows is moved out (Stage 4).
    startup_models.reset();

    bool any_fatal = false;
    if (check_results.empty()) {
        std::printf("\nsanity check: ok\n");
    } else {
        std::printf("\nsanity check:\n");
        for (const auto& result : check_results) {
            const char* tag =
                result.severity == minimal::config::CheckSeverity::Fatal ? "FATAL  " : "warning";
            std::printf("  %s [%s] %s\n", tag, result.check_name.c_str(), result.message.c_str());
            if (result.severity == minimal::config::CheckSeverity::Fatal) any_fatal = true;
        }
    }
    // The session database last. Opening it creates, migrates and sweeps the
    // file under its exclusive lock, which only a server about to serve may
    // do; --check looks at it read-only instead, whatever else it found. Its
    // own failure is one more Fatal, printed the same way.
    std::unique_ptr<minimal::session::SessionDatabase> session_db;
    StopPluginsOnUnwind stop_before_session_db{plugin_teardown};
    if (check_only || !any_fatal) {
        std::vector<minimal::config::CheckResult> db_problems;
        if (check_only) {
            minimal::startup::CheckSessionDatabase(bundle, db_problems);
        } else {
            session_db = minimal::startup::OpenSessionDatabase(bundle, db_problems);
        }
        for (const auto& result : db_problems) {
            if (result.severity == minimal::config::CheckSeverity::Fatal) {
                std::printf("\nsession database:\n  FATAL   [%s] %s\n",
                            result.check_name.c_str(), result.message.c_str());
                any_fatal = true;
            } else {
                // Through the logger alone: it reaches the console and, when
                // serving, the server log -- printing it as well doubled it.
                minimal::common::DefaultLogger().warn("[{}] {}", result.check_name,
                                                      result.message);
            }
        }
    }
    if (any_fatal) {
        std::fprintf(stderr, "\nstartup aborted: fix the fatal problem(s) above and retry\n");
        return plugin_teardown.Exit(1);
    }

    // --- Stage 4: serve ------------------------------------------------------
    // Everything below takes its config from the bundle rather than re-reading
    // the same files -- the model catalog included: the one parse of
    // providers.json, owned here and borrowed by the preset registry, the
    // provider resolver and the command context.
    minimal::config::SettingsConfig settings = bundle.settings;
    minimal::config::ProvidersConfig model_catalog = std::move(bundle.providers);
    std::unique_ptr<minimal::agent::AgentPresetRegistry> presets;
    StopPluginsOnUnwind stop_before_presets{plugin_teardown};
    // Resolved once, after ApplyAliases/SetPermissionKeys above, so preset
    // parsing and permission-default resolution see the live tool vocabulary
    // rather than a hardcoded read/write/edit/bash/glob/grep literal list
    // (ARCHITECTURE.md, "Core vs. plugin surface").
    const minimal::agent::ToolPermissionKeys tool_permission_keys{
        tools.PermissionKeys(), tools.PermissionKeysByPlugin()};
    try {
        presets = std::make_unique<minimal::agent::AgentPresetRegistry>(
            config_dir, settings, model_catalog, tool_permission_keys);
        presets->SetProjectTrust(&project_trust);
        presets->SetExtensions(&preset_extensions);
        presets->SetToolSources(&tool_sources);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "\nconfiguration error (%s): %s\n", config_dir.c_str(), e.what());
        return plugin_teardown.Exit(1);
    }
    if (check_only) {
        std::printf("\ncheck: ok\n");
        return plugin_teardown.Exit(0);
    }

    // Inject discovery (track N): providers.json "discover": true entries list
    // their models through the catalog the backend kind names. AFTER plugin
    // load and BEFORE any Resolve() -- presets resolve lazily, so this is the
    // last point at which the hook can be set before first use. The hook never
    // throws: a failed List is cached as a failed discovery and reported
    // through the miss reporting and ListModels(refresh_discovery) -- the
    // client model picker's ctrl+r -- not here.
    // Conditional: a refresh of a stored listing sends its validators, and a
    // catalog that can answer "unchanged" (ListIfChanged) saves the download
    // and the parse.
    model_catalog.SetDiscoveryHook(minimal::config::RevalidatingDiscoveryHook(
        [&model_catalogs, &pending_tasks, &logger = minimal::common::DefaultLogger()](
            const std::string& kind, const minimal::llm::ProviderConfig& connection,
            const minimal::llm::CatalogValidators& stored) -> minimal::config::DiscoveryOutcome {
            minimal::config::DiscoveryOutcome outcome;
            auto* catalog = model_catalogs.Find(kind);
            if (catalog == nullptr) return outcome;  // catalog_present stays false
            outcome.catalog_present = true;
            try {
                minimal::llm::CatalogListing listing = catalog->ListIfChanged(connection, stored);
                outcome.models = std::move(listing.models);
                outcome.not_modified = listing.not_modified;
                outcome.validators = std::move(listing.validators);
                outcome.ok = true;
                return outcome;
            } catch (const std::exception& error) {
                outcome.error = error.what();
            } catch (...) {
                outcome.error = "unknown error";
            }
            // Cut short by the exit -- the idle one, too, does not wait for a
            // refresh: no failure to warn about.
            if (pending_tasks.cancelled()) {
                logger.info("model discovery for backend kind '{}' stopped: the server is exiting",
                            kind);
            } else {
                logger.warn("model discovery for backend kind '{}' failed: {}", kind,
                            outcome.error);
            }
            return outcome;
        }));

    // Inject metadata enrichment (docs/EXTENSIBILITY.md §2.7), the same
    // AFTER-plugin-load / BEFORE-first-Resolve point the discovery hook uses.
    // The hook consults the metadata registry: the kind's own catalog, else
    // the fallback chain. Every failure inside Lookup is the catalog's own
    // degraded nullopt or a caught throw: an enrichment miss must never fail
    // a resolve. A failed lookup is unavailable, never a remembered miss.
    // Once the server is stopping, none is asked: a discovery refresh filling
    // its listing (the exit joins it before the plugins shut down) would
    // otherwise go on through every model's lookup -- network requests of a
    // catalog that fetches in place -- with the process held up for them.
    model_catalog.SetMetadataHook(
        [&metadata_catalogs, &pending_tasks, &logger = minimal::common::DefaultLogger()](
            const minimal::llm::MetadataQuery& query, minimal::llm::MetadataMatch match)
            -> minimal::llm::MetadataResult {
            if (pending_tasks.cancelled()) return {std::nullopt, /*unavailable=*/true};
            try {
                return metadata_catalogs.LookupForQuery(query, match);
            } catch (const std::exception& error) {
                logger.warn("metadata lookup for '{}' (kind '{}') failed: {}", query.model_id,
                            query.backend, error.what());
                return {std::nullopt, /*unavailable=*/true};
            } catch (...) {
                logger.warn("metadata lookup for '{}' (kind '{}') failed: unknown error",
                            query.model_id, query.backend);
                return {std::nullopt, /*unavailable=*/true};
            }
        });

    // Inject the DISCOVERED-variant params hook (ResolveVariant), the same
    // AFTER-plugin-load / BEFORE-first-Resolve point the two hooks above use.
    // The STATIC "variants": [...] list form already resolved its parameters
    // when the bundle parsed providers.json, with the same registry.
    model_catalog.SetVariantParamsHook(minimal::config::MakeVariantParamsHook(&variant_params));
    // ...and the backends' own reading of a model's advertised ladder.
    model_catalog.SetEffortsHook(minimal::config::MakeEffortsHook(&variant_params));
    // The last good model lists, persisted by earlier servers: served from
    // here on, so a session on a discovered model starts without a fetch.
    // After every hook above -- publishing a listing reads the efforts hook.
    // Nothing is fetched at startup: an interactive client's start asks for
    // the stale lists (ListModels), and ctrl+r for all of them.
    model_catalog.UseDiscoveryCache(
        minimal::common::DataDir() / "model-discovery.json",
        [&model_catalogs](const std::string& kind) { return model_catalogs.Find(kind) != nullptr; });

    // The deadline the discovery hook above is under: every preset resolves
    // the plugins' permission specs and
    // binds their models at resolve time, over the operator's plugins.d slices.
    presets->SetPermissionModels(&permission_models, loader.OperatorPermissionSlices());

    minimal::agent::LoopConfig loop_config;
    loop_config.auto_compact = settings.compaction.auto_compact;
    loop_config.compaction_trigger = settings.compaction.context_compaction_trigger;
    loop_config.compaction_keep_recent_tokens = settings.compaction.compaction_keep_recent_tokens;
    loop_config.compaction_replace_percent = settings.compaction.compaction_replace_percent;
    loop_config.strategy_tool_replies = compaction_strategies.StrayCallReplies();
    loop_config.max_parallel_tool_calls = settings.tools.max_parallel_tool_calls;
    loop_config.max_tool_input_bytes = settings.tools.max_input_bytes;
    loop_config.max_tool_result_bytes = settings.tools.max_result_bytes;
    loop_config.max_tool_result_window_percent = settings.tools.max_result_window_percent;
    loop_config.max_tool_display_bytes = settings.tools.max_display_bytes;
    loop_config.tool_auto_detach = settings.tools.auto_detach;
    loop_config.tool_max_runtime = settings.tools.max_runtime;
    loop_config.token_counters = &token_counters;
    loop_config.token_counter = settings.tokens.counter;
    loop_config.max_retries = settings.provider_retry.max_retries;
    loop_config.retry_base_delay = std::chrono::milliseconds(settings.provider_retry.base_delay_ms);
    loop_config.retry_max_delay = std::chrono::milliseconds(settings.provider_retry.max_delay_ms);
    loop_config.hooks = &hook_dispatcher;

    // S4: the settings-level strategy by NAME, resolved against the registry
    // at each use -- so /config can change it (SessionRegistry::
    // SetCompactionStrategy). An unresolved name (typo, or the providing
    // plugin is disabled -- the sanity check already warned) means the
    // built-in behavior. The registry reaches every session whole (below):
    // an agent preset's `compaction_strategy:` frontmatter resolves against
    // it too, outranking this settings-level choice for that preset.
    loop_config.compaction_strategy = settings.compaction.compaction_strategy;

    // Configure hooks (track O) now that every point -- core's and plugins' --
    // is registered: hooks.json actions resolve onto points, filter fields are
    // validated, and the point map seals (making unguarded Emit from session
    // workers safe). The sanity check validated the same file structurally and
    // reports the same registry-relative findings; its list is what the
    // deduplication below subtracts, so a user sees each warning once. What
    // Configure adds beyond the check is nothing today -- but it OWNS the
    // resolution (the check reads registered points only), so its return value
    // stays the backstop rather than being assumed empty.
    {
        std::unordered_set<std::string> already_reported;
        for (const auto& result : check_results) {
            if (result.check_name == "hooks") already_reported.insert(result.message);
        }
        for (const auto& warning : hook_dispatcher.Configure(bundle.hooks)) {
            if (already_reported.count(warning) != 0) continue;
            std::printf("  warning [hooks] %s\n", warning.c_str());
        }
    }

    // Contributors are configured before the registry exists, so no session
    // can render against unconfigured settings.
    context_contributors.Configure(settings.context_contributors);
    minimal::agent::SessionRegistry::Options session_options;
    // The session reaper: never-attached sessions after the attach guard,
    // detached-quiescent ones after the idle TTL.
    session_options.reaper.initial_attach_guard =
        std::chrono::seconds(settings.sessions.initial_attach_guard_seconds);
    session_options.reaper.detached_idle_ttl =
        std::chrono::seconds(settings.sessions.detached_idle_ttl_seconds);
    session_options.project_commands = &project_commands;
    session_options.signal_router = &signal_router;
    // Project context (AGENTS.md/CLAUDE.md): each session loads its own, from
    // its own project_root, at creation/resume/spawn -- never at startup, since
    // the server serves many project roots and no file belongs to all of them.
    session_options.compaction_model = settings.compaction.compaction_model;
    session_options.prompt_timeout =
        std::chrono::seconds(settings.sessions.unattended_prompt_timeout_seconds);
    // Automatic retention: the sweeper's first pass runs as the registry
    // starts -- required, since this process exits soon after its last
    // client and a periodic tick alone would rarely fire. Each pass is a
    // pending task, so the exit waits for one in progress.
    session_options.retention = settings.sessions.retention;
    session_options.pending_tasks = &pending_tasks;
    minimal::agent::SessionRegistry sessions(*presets, minimal::rpc::FinishSessionWiring,
                                             registries, *session_db, loop_config,
                                             minimal::common::DefaultLogger(),
                                             std::move(session_options));
    // Declared before stop_before_sessions, so unset only after that guard
    // has used it, and before `sessions` goes.
    struct SessionsBeforePlugins {
        PluginTeardown& teardown;
        ~SessionsBeforePlugins() { teardown.sessions = nullptr; }
    } sessions_before_plugins{plugin_teardown};
    plugin_teardown.sessions = &sessions;
    StopPluginsOnUnwind stop_before_sessions{plugin_teardown};
    permission_gate.SetRegistry(&sessions);
    // Declared after `sessions`, so destroyed first: the gate stops answering
    // (denies) before the registry it forwards to goes away.
    struct PermissionGateUnwire {
        minimal::agent::SessionPermissionGate& gate;
        ~PermissionGateUnwire() { gate.SetRegistry(nullptr); }
    } permission_gate_unwire{permission_gate};

    // Stage-4 wiring for the core support service Provided above (see the
    // comment there): the dependencies only exist now. Serving has not
    // started, so this is still ahead of any Find().
    // A plugin's reopen (the scheduler's fire) launches through the resume
    // path, with what every resume takes.
    session_support.Wire(sessions, *session_db, *presets,
                         {.settings = &settings,
                          .advisors = registries.permission_advisors,
                          .signal_router = &signal_router,
                          .round_gates = registries.round_gates});

    // core.child_sessions, wired the same way. The advisor is resolved ONCE
    // from the config against the loaded plugins; an unset advisor or a name
    // that resolved to nothing (warned by the sanity check) both leave it
    // null, which is the no-advisor default everywhere.
    {
        minimal::agent::ChildSessions::Options child_options;
        child_options.tool_sources = &tool_sources;
        child_options.advisor = settings.permissions.advisor
                                    ? permission_advisors.Find(*settings.permissions.advisor)
                                    : nullptr;
        child_options.advisor_inherit = settings.permissions.advisor_inherit;
        child_options.advisor_timeout =
            std::chrono::milliseconds(settings.permissions.advisor_timeout_ms);
        // A stored child a Continue reopens goes through the resume path,
        // with what every resume takes.
        child_options.settings = &settings;
        child_options.advisors = registries.permission_advisors;
        child_options.signal_router = &signal_router;
        child_options.round_gates = registries.round_gates;
        child_sessions.Wire(sessions, *session_db, *presets, std::move(child_options));
    }
    // Declared after `sessions`, so destroyed first: the service stops
    // starting children before the registry they would join goes away.
    struct ChildSessionsUnwire {
        minimal::agent::ChildSessions& service;
        ~ChildSessionsUnwire() { service.Unwire(); }
    } child_sessions_unwire{child_sessions};
    // Every tool is registered by now. A reference that renders as a plain
    // name is logged once: several declarers is worth a warning (only a
    // qualified reference picks one); none is usually a companion plugin
    // that is not loaded, which the description's wording already allows.
    for (const auto& unresolved : tools.UnresolvedToolReferences()) {
        if (unresolved.claimants.empty()) {
            minimal::common::DefaultLogger().info(
                "tool '{}': {} names no loaded tool; it reads as the plain name",
                unresolved.tool, unresolved.reference);
            continue;
        }
        std::string claimants;
        for (const auto& plugin : unresolved.claimants) {
            claimants += (claimants.empty() ? "" : ", ") + (plugin.empty() ? "core" : plugin);
        }
        minimal::common::DefaultLogger().warn(
            "tool '{}': {} is declared by {} -- it reads as the plain name; a qualified "
            "{{tool:<plugin>.<name>}} would pick one",
            unresolved.tool, unresolved.reference, claimants);
    }

    // The background discovery refresh an interactive client's start asks
    // for (ListModels.refresh_discovery_in_background): the stale listings
    // only (kDiscoveryRefreshMinAge), on its own thread, a pending task while
    // it runs -- a model-metadata one, which does not hold the server: a
    // client that quits at once does not leave the server up for the
    // refresh, which its exit cancels (the next start asks again). One at a
    // time -- a second request while one runs is already served by it (and
    // RefreshDiscovery coalesces concurrent callers anyway). Never started
    // by a headless client: short runs must neither wait on catalogs nor
    // rate-limit each other on them. Joined at exit, always: the worker uses
    // the catalog and the plugins' catalogs, which die with this frame, so
    // it must not outlive it. The join is short: every fetch the refresh
    // makes -- each listing, and a metadata download a listing's fill
    // starts -- is a pending task of its own, and stops at the cancel the
    // exit raises before the join (within a second: the HTTP client's abort
    // poll); the fill asks no metadata catalog from then on (the metadata
    // hook above). Past kWarmupExitWait the wait says what it is waiting
    // for.
    struct DiscoveryRefresher {
        std::mutex mutex;
        std::thread worker;
        std::shared_future<void> done;
        minimal::lifetime::PendingTasks* tasks_started_with = nullptr;
        void Start(const minimal::config::ProvidersConfig& catalog,
                   minimal::lifetime::PendingTasks& tasks) {
            std::lock_guard<std::mutex> lock(mutex);
            tasks_started_with = &tasks;
            if (worker.joinable()) {
                if (done.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                worker.join();
            }
            std::promise<void> promise;
            done = promise.get_future().share();
            auto task = tasks.Begin("discovery: model list refresh",
                                    minimal::lifetime::PendingTaskKind::kModelMetadata);
            worker = std::thread([&catalog, &logger = minimal::common::DefaultLogger(),
                                  task = std::move(task),
                                  promise = std::move(promise)]() mutable {
                try {
                    for (const auto& outcome : catalog.RefreshStaleDiscovery()) {
                        if (!outcome.fetched) {
                            // Young enough to keep (kDiscoveryRefreshMinAge):
                            // no request was made.
                            logger.debug("model discovery: '{}' kept as listed ({} model(s))",
                                         outcome.provider, outcome.model_count);
                        } else if (outcome.ok) {
                            logger.info("model discovery: '{}' -> {} model(s)", outcome.provider,
                                        outcome.model_count);
                        } else if (task->cancel_requested()) {
                            logger.info("model discovery: '{}' not refreshed: the server is "
                                        "exiting",
                                        outcome.provider);
                        } else {
                            logger.warn("model discovery: '{}' failed: {}", outcome.provider,
                                        outcome.error);
                        }
                    }
                    // Then the static models' metadata, which no session
                    // start asks for (ResolveCached never does): what fills
                    // their windows in the list and, through the catalog
                    // watch, in the sessions already running on them.
                    catalog.EnrichStaticModels([&task] { return task->cancel_requested(); });
                } catch (const std::exception& error) {
                    if (task->cancel_requested()) {
                        logger.info("model discovery refresh stopped: the server is exiting");
                    } else {
                        logger.warn("model discovery refresh failed: {}", error.what());
                    }
                } catch (...) {
                    if (task->cancel_requested()) {
                        logger.info("model discovery refresh stopped: the server is exiting");
                    } else {
                        logger.warn("model discovery refresh failed: unknown error");
                    }
                }
                task.reset();  // the indicator's fetch is over
                promise.set_value();
            });
        }
        void Finish() {
            std::lock_guard<std::mutex> lock(mutex);
            if (!worker.joinable()) return;
            if (done.wait_for(minimal::startup::kWarmupExitWait) != std::future_status::ready) {
                minimal::common::DefaultLogger().warn(
                    "model discovery refresh still running {} s after its fetches were "
                    "cancelled; waiting for it before exiting",
                    minimal::startup::kWarmupExitWait.count());
            }
            worker.join();
        }
        // Every way out of this frame, a throw included: a joinable thread's
        // destructor would terminate the process. A throw may leave before
        // the exit raised the cancel its fetches stop at: raised here then
        // (idempotent; `pending_tasks` outlives this).
        ~DiscoveryRefresher() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (worker.joinable() && tasks_started_with != nullptr) {
                    tasks_started_with->CancelAll();
                }
            }
            Finish();
        }
    } discovery_refresher;

    // Fluid model metadata: a refresh completing in the background -- a
    // listing published, a metadata catalog's data replaced -- re-resolves
    // the model list and the live sessions' limits, and tells every client
    // (Presence). The hooks share the watch's signal, not the watch: a
    // refresh thread still running below (discovery_refresher, a plugin's
    // fetch) signals nobody once the watch is gone. Declared after
    // `sessions`, so stopped before the registry it walks; unhooked and
    // stopped before plugin shutdown (a pass asks the plugins' metadata
    // catalogs), and on every other way out.
    minimal::rpc::CatalogWatch catalog_watch(*presets, sessions);
    model_catalog.SetChangedHook(catalog_watch.ChangedHook());
    pending_tasks.SetEndListener(catalog_watch.EndListener());
    // A change between the watch's first look and the hooks is caught by
    // one pass now.
    catalog_watch.ChangedHook()();
    struct CatalogWatchUnhook {
        minimal::config::ProvidersConfig& catalog;
        minimal::lifetime::PendingTasks& tasks;
        minimal::rpc::CatalogWatch& watch;
        PluginTeardown& teardown;
        void Run() {
            catalog.SetChangedHook({});
            tasks.SetEndListener({});
            watch.Stop();
        }
        ~CatalogWatchUnhook() {
            Run();
            teardown.before_plugins_stop = nullptr;
        }
    } catalog_watch_unhook{model_catalog, pending_tasks, catalog_watch, plugin_teardown};
    // An early exit (a failed bind, a throw) stops the plugins through
    // plugin_teardown, before this frame reaches the struct above. A
    // discovery refresh asks the plugins' catalogs, so it is joined first,
    // as on the normal exit (its fetches were cancelled with the pending
    // tasks).
    plugin_teardown.before_plugins_stop = [&catalog_watch_unhook, &discovery_refresher] {
        catalog_watch_unhook.Run();
        discovery_refresher.Finish();
    };

    // settings.json's live fields, from /config: the default agent and model
    // every new session starts with, the fallback models, and the compaction
    // strategy -- new
    // sessions at once, a running one at its /reload. The catalog generation
    // moves with the advertised default, so an open picker lists it again.
    // A change to a strategy no plugin registered is refused, and then
    // nothing is taken: the file stays saved, and a restart warns and falls
    // back to the built-in. Emptied before the registry
    // goes (the RPC server, declared below, stops first).
    {
        std::lock_guard<std::mutex> lock(settings_reconfigure->mu);
        settings_reconfigure->apply = [&presets, &sessions, &compaction_strategies,
                                       changed = catalog_watch.ChangedHook()](
                                          const nlohmann::json& file, std::string& error) {
            if (!minimal::agent::ApplyLiveSettings(file, *presets, sessions,
                                                   compaction_strategies, error)) {
                return false;
            }
            changed();
            return true;
        };
    }
    struct SettingsReconfigureReset {
        std::shared_ptr<SettingsReconfigureSlot> slot;
        ~SettingsReconfigureReset() {
            std::lock_guard<std::mutex> lock(slot->mu);
            slot->apply = nullptr;
        }
    } settings_reconfigure_reset{settings_reconfigure};

    minimal::rpc::SessionServiceImpl::Options service_options;
    service_options.project_commands = &project_commands;
    service_options.pending_tasks = &pending_tasks;
    service_options.catalog_watch = &catalog_watch;
    service_options.presets = presets.get();
    service_options.signal_router = &signal_router;
    if (settings.server.discovery_warmup) {
        service_options.refresh_discovery_in_background = [&discovery_refresher, &model_catalog,
                                                            &pending_tasks] {
            discovery_refresher.Start(model_catalog, pending_tasks);
        };
    }
    minimal::rpc::SessionServiceImpl service(sessions, *session_db, settings,
                                             minimal::common::DefaultLogger(), registries,
                                             std::move(service_options));
    StopPluginsOnUnwind stop_before_service{plugin_teardown};

    // The signal path is armed BEFORE the bind: the listener serves the
    // moment it is bound, so a client may reach this server -- and stop it --
    // before the watcher below runs. Armed only once the watcher started,
    // SIGTERM in that window kept its default action and killed the process
    // outright, its socket file left behind. From here a signal's byte waits
    // in the pipe until the watcher reads it, and becomes the same graceful
    // shutdown.
    shutdown_watcher_ready = 1;
    // Disarmed again however the frame leaves before the watcher runs -- the
    // bind, the lock or the thread's own start throwing: with nobody to read
    // the pipe, a signal during the teardown that follows must take its
    // default action, not vanish into it.
    struct DisarmUnlessWatched {
        bool watched = false;
        ~DisarmUnlessWatched() {
            if (!watched) shutdown_watcher_ready = 0;
        }
    } disarm_unless_watched;
    minimal::rpc::Server server(service, socket_path);
    StopPluginsOnUnwind stop_before_server{plugin_teardown};

    if (!server.listening()) {
        // Nothing will read the pipe: a signal from here takes its default
        // action again (one that landed meanwhile is moot -- this exits).
        shutdown_watcher_ready = 0;
        std::fprintf(stderr, "\ncannot listen on %s: %s\n", socket_path.c_str(),
                     server.listen_problem().c_str());
        return plugin_teardown.Exit(1);
    }
    startup_deadline.Disarm();
    exit_lock.emplace(socket_path);

    // The signal watcher turns the self-pipe byte (written by the signal
    // handler, which must stay async-signal-safe) into the same graceful
    // RequestShutdown the idle exit drives. Started the moment the deadline
    // is disarmed -- a byte written since the bind waits for it -- and
    // joined right after Wait() returns, so it cannot touch `server` during
    // teardown. Its one blocking read happens outside any lock; a
    // RequestShutdown landing before Wait() makes Wait() return at once.
    std::thread signal_watcher([&server, &exit_lock] {
        char byte = 0;
        while (::read(shutdown_pipe_fds[0], &byte, 1) < 0 && errno == EINTR) {
        }
        // One byte is all this thread reads: from here a further signal
        // takes its default action -- the way to cut short a drain of up to
        // kShutdownGrace -- instead of landing in a pipe nobody reads.
        shutdown_watcher_ready = 0;
        // Only a signal says so: the join's wake byte ends a normal (idle)
        // exit, which is not a signal, and whose drain took the lock already.
        if (byte == kSignalByte) {
            std::fprintf(stderr, "\nshutting down (signal received)\n");
            // The lock BEFORE the gate closes, as the idle exit takes it: a
            // client the closing gate turns away then waits for this process
            // to be gone, and the next server cannot open the stores before
            // this one has closed them. A client holding the lock is mid-probe
            // (it reaches this server, still serving, and lets go) or mid-spawn;
            // the wait for it is bounded, and a second signal cuts it short.
            if (!exit_lock->HoldUntilExit(
                    std::chrono::steady_clock::now() + minimal::rpc::kSignalExitLockWait,
                    minimal::rpc::kSignalExitLockPoll)) {
                std::fprintf(stderr,
                             "a client held the spawn lock for %lld ms; shutting down without "
                             "it\n",
                             static_cast<long long>(minimal::rpc::kSignalExitLockWait.count()));
            }
        }
        server.RequestShutdown();
    });
    disarm_unless_watched.watched = true;  // the watcher's to clear from here
    // Ends the watcher on every way out of this frame (a throw included): a
    // normal idle exit produces no signal byte, and the pipe's write end stays
    // open for the process's whole life. The RequestShutdown the watcher then
    // issues is idempotent. Past the join nothing reads the pipe, so a second
    // signal takes its default action again -- the way to cut a slow
    // teardown short -- instead of vanishing into it.
    struct WatcherJoin {
        std::thread& watcher;
        void operator()() {
            if (!watcher.joinable()) return;
            const char wake = kWakeByte;
            (void)!::write(shutdown_pipe_fds[1], &wake, 1);
            watcher.join();
            shutdown_watcher_ready = 0;
        }
        ~WatcherJoin() { (*this)(); }
    } join_signal_watcher{signal_watcher};

    // Every long-lived descriptor this process will ever own is open by NOW
    // (logging, the session database, plugin storage, the signal pipe, and --
    // since the line above -- gRPC's listen socket): mark them all
    // close-on-exec so a bash command, MCP stdio server or hook action
    // inherits only what its spawner explicitly dups. The sweep used to run
    // BEFORE Server construction, so gRPC's socket escaped it -- the exact
    // descriptor class the sweep exists for. Retires the §7 fd-hygiene gap
    // structurally instead of chasing each spawner's fds. (Accepted
    // connections and post-sweep opens remain per-spawner obligations.)
    const auto cloexec_marked = minimal::common::MarkInheritedFdsCloseOnExec();
    if (cloexec_marked != 0) {
        std::printf("  fd hygiene: %zu descriptor(s) marked close-on-exec\n", cloexec_marked);
    }
    if (open_files) {
        std::printf("  open files: soft limit raised %llu -> %llu\n",
                    static_cast<unsigned long long>(open_files->before),
                    static_cast<unsigned long long>(open_files->after));
    }

    // The process's own periodic duties. S5: a session outlives the client
    // that opened it, so "last client detached" does not mean "safe to exit"
    // -- the idle exit waits for no call in flight (a client's presence among
    // them), no attached client, no session holding the process up and no
    // pending task ("awaiting first client" first), then server.idle_grace_ms.
    // RequestShutdown, not Shutdown: this fires from the housekeeping thread,
    // and the blocking form would wait for itself.
    minimal::rpc::ServerHousekeeping::Config housekeeping_config;
    housekeeping_config.idle_grace = std::chrono::milliseconds(settings.server.idle_grace_ms);
    housekeeping_config.gate = &service.gate();
    housekeeping_config.tasks = &pending_tasks;
    // The spawner keeps its end of the pipe until its hold is in: closed
    // before any call, it quit, and nobody is coming (server_handover.hpp).
    if (spawner_pipe_fd >= 0) {
        housekeeping_config.spawner_gone = [spawner_pipe_fd] {
            return minimal::common::PipeReaderClosed(spawner_pipe_fd);
        };
    }
    housekeeping_config.holds = [&service, &sessions] {
        return service.attached_clients() > 0 || sessions.AnySessionHolds();
    };
    housekeeping_config.take_spawn_lock = [&exit_lock] { return exit_lock->TryAcquire(); };
    housekeeping_config.release_spawn_lock = [&exit_lock] { exit_lock->Release(); };
    housekeeping_config.on_exit = [&server, &exit_lock] {
        (void)exit_lock->HoldUntilExit();  // taken by the drain; kept from here
        server.RequestShutdown();
    };
    // wal_autocheckpoint=0 moved checkpoint I/O off the append path onto this
    // thread.
    housekeeping_config.periodic_checkpoint = [&session_db] {
        using CheckpointOutcome = minimal::session::SessionDatabase::CheckpointOutcome;
        const CheckpointOutcome outcome = session_db->MaybeRunPassiveCheckpoint();
        if (outcome != CheckpointOutcome::kFailed) return;
        // Log at 1 then every doubling (1, 2, 4, 8...) so a persistently
        // pinned WAL is visible without a line per tick.
        const auto failures = session_db->checkpoint_failures();
        if ((failures & (failures - 1)) == 0) {
            minimal::common::DefaultLogger().warn(
                "session database: WAL checkpoint failed ({} consecutive); the WAL keeps "
                "growing until one succeeds -- an out-of-process reader may be pinning it",
                failures);
        }
    };
    minimal::rpc::ServerHousekeeping housekeeping(std::move(housekeeping_config));
    StopPluginsOnUnwind stop_before_housekeeping{plugin_teardown};

    std::printf("\nlistening on %s\n", server.target().c_str());
    std::fflush(stdout);

    server.Wait();
    join_signal_watcher();
    // Background work is asked to stop now: whatever still runs (a signal
    // stopped the server mid-task) winds down while the rest tears down.
    pending_tasks.CancelAll();
    // A discovery refresh is done already unless a signal cut serving short
    // (it is a pending task); one still fetching stops here -- its fetches
    // are pending tasks too -- and is joined below, before plugin shutdown.

    // Stop both periodic threads before the exit cascade: housekeeping's
    // callbacks capture `service`, `server`, `sessions` and `session_db` by
    // reference, and the reaper terminates sessions. MCP teardown between
    // server.Wait() and the registry's destruction takes seconds -- a real
    // window, not a formality.
    housekeeping.Stop();
    // A config check in flight reaches the session registry (model refs)
    // and plugin code: both go away below, so the checks stop first.
    plugin_config_endpoint.Stop();
    // A catalog pass asks the plugins' metadata catalogs and walks the
    // sessions: it ends before either goes.
    catalog_watch_unhook.Run();
    sessions.StopReaper();
    sessions.TerminateAll();
    // A discovery refresh uses model_catalog and the plugins' catalogs: it is
    // joined before their plugins shut down and before this frame destroys
    // them. Its fetches were cancelled with the pending tasks above.
    discovery_refresher.Finish();
    // Plugins that own threads, processes or connections tied to host
    // objects (the MCP plugin's server processes and reaper) stop them now:
    // every session is gone, and the registries they reference die with
    // main's frame, before any plugin static destructor would run.
    // ShutdownAll drains and releases the observers first -- NOW, not in
    // ~SessionObserverRegistry: `observers` is declared before `services`,
    // `session_support`, `session_db` and `sessions`, so its destructor runs
    // after all of them, and the backlog it drains (TerminateAll's
    // OnSessionEnded among it) plus any observer-owned worker (auto-naming's
    // rename) reach exactly those. It waits for the advise threads too.
    loader.ShutdownAll();
    return 0;
}

int main(int argc, char** argv) {
    // Everything below the argument parse can throw (plugin discovery, config
    // loading, registry construction): uncaught, that is std::terminate with
    // no message, and an operator staring at a dead server with an empty log.
    try {
        // `plugin ...`: the config CLI (plugin_cli.hpp) -- no banner, no
        // startup, nothing but the plugins.d file it was asked about.
        if (argc >= 2 && std::strcmp(argv[1], "plugin") == 0) {
            return minimal::server::RunPluginCli({argv + 2, argv + argc},
                                                 minimal::common::ConfigDir());
        }
        return RunServer(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "minimal-server: fatal: %s\n", error.what());
    } catch (...) {
        std::fprintf(stderr, "minimal-server: fatal: unknown exception\n");
    }
    return 1;
}
