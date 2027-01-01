// Client auto-spawn: connect-or-start for the local server.
//
// Tier 1 (pure) covers the target classification and binary resolution; tier 4
// runs the REAL lifecycle against the REAL minimal-server binary: spawn, serve,
// then the idle reaper's self-exit -- the property the whole design leans on
// ("a client-spawned server cleans itself up", ARCHITECTURE.md Distribution).
// The binary path arrives from CMake as a compile definition, the same way the
// MCP fake server does.
//
// ConfigDir/DataDir resolve from env, and the forked server inherits the test
// process's environment -- so setenv BEFORE the spawn redirects the spawned
// server's config, data and log into the temp dir. catch_discover_tests runs
// each TEST_CASE as its own process, so the env writes stay contained.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <csignal>
#include <sys/stat.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <future>
#include <mutex>
#include <sstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "minimal/rpc/session_wiring.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/client/server_spawn.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/state.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/server_housekeeping.hpp"
#include "minimal/common/server_handover.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "deadline.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/client/connection_policy.hpp"

extern char** environ;  // posix_spawn's; no header declares it on macOS

using namespace std::chrono_literals;
using namespace minimal;

using minimal::client::EnsureServerRunning;
using minimal::client::IsSpawnableTarget;
using minimal::client::LocateServerBinary;
using minimal::client::SpawnOptions;

namespace {

#ifndef MINIMAL_SPAWN_TEST_SERVER
#error "MINIMAL_SPAWN_TEST_SERVER must name the built minimal-server binary"
#endif

// The spawn budget of every test that cold-starts the real server: past the
// production 25s, because a cold minimal-server (every bundled plugin loaded,
// sanity-checked) on a loaded CI runner is what it waits on, and the bound is
// a hang guard, not the property under test.
SpawnOptions ColdStartOptions() {
    SpawnOptions options;
    options.startup_timeout = std::chrono::seconds(60);
    return options;
}

// The read end of a spawned server's liveness pipe (EnsureServerRunning's
// `liveness`), kept while the test goes on to use the server: closed before
// any call, it tells the server its spawner is gone, and it exits.
struct Liveness {
    int fd = -1;
    Liveness() = default;
    Liveness(const Liveness&) = delete;
    Liveness& operator=(const Liveness&) = delete;
    ~Liveness() {
        if (fd >= 0) ::close(fd);
    }
};

void SeedConfig(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir / "agents");
    const auto write = [&dir](const std::filesystem::path& relative, const std::string& body) {
        std::ofstream(dir / relative) << body;
    };
    // The sanity check's floor: one provider, one preset naming it. The provider
    // never has to answer -- the turn tests live elsewhere; this server only has
    // to come up, listen, and idle out.
    write("providers.json",
          R"({"providers": {"main": {"backend": "openai", "url": "http://127.0.0.1:9/v1",)"
          R"( "api_key": "test", "models": {"test-model": {}}}}})");
    write("settings.json", R"({"default_agent_preset": "main", "default_model": "main/test-model"})");
    write("agents/main.md",
          "---\nname: main\nmodel: main/test-model\n---\nYou help.\n");
}

// A socket file nobody listens on: what a crashed server leaves behind.
// connect() to it answers ECONNREFUSED.
void MakeStaleSocket(const std::filesystem::path& path) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    REQUIRE(path.native().size() < sizeof(address.sun_path));
    std::memcpy(address.sun_path, path.c_str(), path.native().size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    ::close(fd);
    REQUIRE(std::filesystem::exists(path));
}

}  // namespace

namespace {

// RAII env var override: restored however the test ends -- a failed REQUIRE
// skips a trailing unsetenv, and a leaked MINIMAL_CONFIG_DIR pointed every
// later test (random order) at this test's deleted temp dir.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

}  // namespace

TEST_CASE("spawnable targets are unix sockets, nothing else", "[server_spawn]") {
    CHECK(IsSpawnableTarget("unix:///tmp/x.sock"));
    CHECK(IsSpawnableTarget("unix://" + (minimal::common::DataDir() / "server.sock").string()));
    CHECK_FALSE(IsSpawnableTarget(""));
    CHECK_FALSE(IsSpawnableTarget("localhost:9000"));
    CHECK_FALSE(IsSpawnableTarget("127.0.0.1:9000"));
    CHECK_FALSE(IsSpawnableTarget("dns:///example.internal:9000"));
    CHECK_FALSE(IsSpawnableTarget("unix-abstract://minimall"));
}

TEST_CASE("LocateServerBinary honours MINIMAL_SERVER_BIN", "[server_spawn]") {
    minimal::testing::TempDir dir;
    const auto script = dir.path() / "fake-server";
    {
        std::ofstream out(script);
        out << "#!/bin/sh\nexit 0\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_exec);

    ScopedEnv server_env("MINIMAL_SERVER_BIN", script.string().c_str());
    CHECK(LocateServerBinary() == script.string());
}

TEST_CASE("LocateServerBinary anchors a relative MINIMAL_SERVER_BIN at the cwd",
          "[server_spawn][regression]") {
    // The spawned child chdirs to / before its exec: unanchored, a relative
    // override named nothing there.
    ScopedEnv server_env("MINIMAL_SERVER_BIN", "build/src/server/minimal-server");
    const std::filesystem::path located = LocateServerBinary();
    CHECK(located.is_absolute());
    CHECK(located == std::filesystem::current_path() / "build/src/server/minimal-server");
}

TEST_CASE("EnsureServerRunning with spawn disabled fails fast on a dead target",
          "[server_spawn]") {
    minimal::testing::TempDir dir;
    const std::string target = "unix://" + (dir.path() / "nobody.sock").string();

    SpawnOptions options;
    options.enabled = false;
    const auto started = std::chrono::steady_clock::now();
    CHECK_FALSE(EnsureServerRunning(target, options));
    // No probe of the STARTUP timeout: the failure must be near-instant, not a
    // polite 25 s stall in every script that opted out.
    CHECK(std::chrono::steady_clock::now() - started < 10s);
}

TEST_CASE("EnsureServerRunning recognises an already-running server without spawning",
          "[server_spawn][e2e]") {
    // The no-spawn happy path, against a real listener: an in-process
    // rpc::Server plays the role of the server the user started by hand.
    minimal::testing::TempDir dir;
    const auto socket = dir.path() / "already.sock";
    const std::string target = "unix://" + socket.string();

    // A service needs a registry; the smallest real one serves nothing here --
    // only the transport has to come up for WaitForConnected. SeedConfig gives
    // the preset registry its floor (one agents/*.md), like every other fixture.
    SeedConfig(dir.path());
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    agent::SessionObserverRegistry observers{common::DefaultLogger()};
    session::SessionDatabase db{dir.path() / "sessions.db"};
    config::SettingsConfig settings;
    agent::AgentPresetRegistry presets{dir.path(), settings};
    agent::SessionRegistry registry{presets, rpc::FinishSessionWiring,
        plugins::HostRegistries{.tools = &tools,
                                .providers = &providers,
                                .observers = &observers},
        db, agent::LoopConfig{}, common::DefaultLogger()};
    rpc::SessionServiceImpl service{registry, db, settings,
                                    common::DefaultLogger()};
    rpc::Server server{service, socket};
    REQUIRE(server.listening());

    SpawnOptions options;  // enabled: the assertion is that NO spawn happens
    REQUIRE(EnsureServerRunning(target, options));

    client::SessionClient probe{target};
    CHECK(probe.WaitForConnected(30s));

    // The handshake every client runs next: this server IS this build.
    const auto info = probe.GetServerInfo();
    REQUIRE(info.status.ok());
    CHECK(info.info.abi_tag() == common::AbiTag());
    CHECK(info.info.version() == common::Version());
    CHECK(info.info.pid() == static_cast<std::int64_t>(::getpid()));
    CHECK(client::CheckServerBuild(info.status, info.info, target, false).verdict ==
          client::ServerBuildCheck::Verdict::kSame);
}

namespace {

// An in-process server -- the smallest real stack behind rpc::Server -- that
// exits through the real idle exit (ServerHousekeeping), ticked by the test.
// `config_dir` must be seeded; its store is its own. The spawn lock is the
// test's, declared before the server so it outlives the stores -- as the
// exiting process's does in main().
struct DrainingServer {
    DrainingServer(const std::filesystem::path& config_dir, const std::filesystem::path& socket)
        : db(config_dir / "in-process-sessions.db"),
          presets(config_dir, settings),
          registry(presets, rpc::FinishSessionWiring,
                   plugins::HostRegistries{
                       .tools = &tools, .providers = &providers, .observers = &observers},
                   db, agent::LoopConfig{}, common::DefaultLogger()),
          service(registry, db, settings, common::DefaultLogger()),
          server(service, socket) {}

    rpc::ServerHousekeeping::Config Housekeeping(common::SpawnLock& exit_lock) {
        rpc::ServerHousekeeping::Config config;
        config.idle_grace = 1s;
        config.gate = &service.gate();
        config.holds = [this] { return service.attached_clients() > 0; };
        config.take_spawn_lock = [&exit_lock] { return exit_lock.TryAcquire(); };
        config.release_spawn_lock = [&exit_lock] { exit_lock.Release(); };
        config.on_exit = [this, &exit_lock] {
            (void)exit_lock.HoldUntilExit();
            server.RequestShutdown();
        };
        config.tick = std::chrono::hours(1);  // every tick is the test's
        return config;
    }

    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    agent::SessionObserverRegistry observers{common::DefaultLogger()};
    session::SessionDatabase db;
    config::SettingsConfig settings;
    agent::AgentPresetRegistry presets;
    agent::SessionRegistry registry;
    rpc::SessionServiceImpl service;
    rpc::Server server;
};

// Stops the real server process `pid` and waits until it is gone, socket and
// process both; SIGKILL once that took too long. True when it went cleanly.
// Asserts nothing: it also runs from SpawnedServerGuard's destructor, during
// a failed test's unwinding.
bool StopServerProcess(std::int64_t pid, const std::filesystem::path& socket) {
    if (pid <= 0 || pid == static_cast<std::int64_t>(::getpid())) return false;
    ::kill(static_cast<pid_t>(pid), SIGTERM);
    const bool gone = minimal::testing::WaitForDeadline(
        60s,
        [&] {
            return !std::filesystem::exists(socket) &&
                   ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
        },
        100ms);
    if (!gone) ::kill(static_cast<pid_t>(pid), SIGKILL);
    return gone;
}

// Stops the real server a test's client spawned (its pid from GetServerInfo)
// and waits until it is gone, socket and process both: no test leaves either
// behind. A clean exit removes the socket; one left behind means the server
// was killed rather than shut down, and its log says how far it got.
void StopSpawnedServer(std::int64_t pid, const std::filesystem::path& socket) {
    REQUIRE(pid > 0);
    REQUIRE(pid != static_cast<std::int64_t>(::getpid()));
    const bool gone = StopServerProcess(pid, socket);
    if (!gone) {
        std::ifstream in(minimal::client::SpawnedServerLogPath());
        std::stringstream body;
        body << in.rdbuf();
        UNSCOPED_INFO("server log:\n" << body.str());
    }
    CHECK_FALSE(std::filesystem::exists(socket));
    CHECK(gone);
}

// However a test that lets its client spawn the real server ends -- a failed
// REQUIRE included -- no server process outlives it: on the way out the
// guard first waits out the test's client (`settle`: one still running may
// yet spawn one), then stops whatever other process answers on the socket.
// A test that stopped the server itself (StopSpawnedServer) disarms it.
class SpawnedServerGuard {
public:
    explicit SpawnedServerGuard(std::filesystem::path socket) : socket_(std::move(socket)) {}
    ~SpawnedServerGuard() {
        if (disarmed_) return;
        try {
            if (settle_) settle_();
            client::SessionClient probe{"unix://" + socket_.string()};
            const auto info = probe.GetServerInfo();
            if (info.status.ok()) (void)StopServerProcess(info.info.pid(), socket_);
        } catch (...) {
            // Unwinding already: a second exception would terminate the run.
        }
    }
    SpawnedServerGuard(const SpawnedServerGuard&) = delete;
    SpawnedServerGuard& operator=(const SpawnedServerGuard&) = delete;

    void Settle(std::function<void()> settle) { settle_ = std::move(settle); }
    void Disarm() { disarmed_ = true; }

private:
    std::filesystem::path socket_;
    std::function<void()> settle_;
    bool disarmed_ = false;
};

}  // namespace

TEST_CASE("an exit racing a new connect: the client that reached the listener is served",
          "[server_spawn][e2e][drain]") {
    minimal::testing::TempDir dir;
    SeedConfig(dir.path());
    const auto socket = dir.path() / "race.sock";
    const std::string target = "unix://" + socket.string();
    common::SpawnLock exit_lock(socket);
    DrainingServer a(dir.path(), socket);
    REQUIRE(a.server.listening());

    // The drain has begun -- nothing in flight, the idle grace is out -- and
    // a client connects right then, before the listener closes.
    std::optional<minimal::testing::BackgroundResult<client::HeldConnection>> arriving;
    auto config = a.Housekeeping(exit_lock);
    config.on_drain_begun = [&] {
        if (arriving) return;
        const auto before = a.service.gate().admitted();
        arriving.emplace([target] {
            SpawnOptions no_spawn;
            no_spawn.enabled = false;
            return client::ConnectAndHold(target, no_spawn);
        });
        // Back to the drain only once the server has admitted its call.
        REQUIRE(minimal::testing::WaitForDeadline(
            60s, [&] { return a.service.gate().admitted() > before; }));
    };
    rpc::ServerHousekeeping housekeeping(std::move(config));
    const auto t0 = std::chrono::steady_clock::now();
    housekeeping.Tick(t0);
    housekeeping.Tick(t0 + 1100ms);  // the drain begins, the client cancels it

    CHECK_FALSE(housekeeping.exiting());
    REQUIRE(arriving);
    REQUIRE(arriving->WaitFor(60s));
    auto held = arriving->Get();
    REQUIRE(held.connected);
    CHECK(held.hold.ok());
    CHECK(a.service.gate().state() == rpc::CallGate::State::kServing);
    // The lock the drain took went with it: another client may spawn again.
    common::SpawnLock other(socket);
    CHECK(other.TryAcquire());
    other.Release();

    // While it holds the server, no grace runs out.
    for (int i = 2; i < 10; ++i) housekeeping.Tick(t0 + i * 1s);
    CHECK_FALSE(housekeeping.exiting());
    housekeeping.Stop();
}

TEST_CASE("a client arriving mid-exit is handed to a fresh server, not a failure",
          "[server_spawn][e2e][drain]") {
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    std::filesystem::create_directories(minimal::common::DataDir());
    const auto socket = minimal::common::DataDir() / "handover.sock";
    const std::string target = "unix://" + socket.string();

    // Server A plays the one on its way out; the fresh one is the real binary.
    // The lock is A's process's: it goes when "A's process" (this optional)
    // does.
    std::optional<common::SpawnLock> exit_lock;
    exit_lock.emplace(socket);
    auto a = std::make_unique<DrainingServer>(config_dir, socket);
    REQUIRE(a->server.listening());
    struct Progress {
        std::mutex mutex;
        std::vector<std::string> lines;
    };
    const auto progress = std::make_shared<Progress>();
    std::optional<minimal::testing::BackgroundResult<client::HeldConnection>> arriving;
    SpawnedServerGuard spawned(socket);
    // The client waits on A's lock: A goes (and the lock with it) before the
    // guard waits for the client.
    spawned.Settle([&] {
        a.reset();
        exit_lock.reset();
        if (arriving) (void)arriving->WaitFor(90s);
    });
    auto config = a->Housekeeping(*exit_lock);
    config.on_drain_committed = [&] {
        // Past the commit, before the listener closes: this client is turned
        // away as draining, and waits on the spawn lock A now holds.
        arriving.emplace([target, progress] {
            SpawnOptions options;
            options.startup_timeout = 60s;  // a loaded runner's cold start
            return client::ConnectAndHold(target, options, [progress](const std::string& line) {
                const std::lock_guard lock(progress->mutex);
                progress->lines.push_back(line);
            });
        });
        REQUIRE(minimal::testing::WaitForDeadline(
            60s, [&] { return a->service.gate().refused() >= 1; }));
    };
    auto housekeeping = std::make_unique<rpc::ServerHousekeeping>(std::move(config));
    const auto t0 = std::chrono::steady_clock::now();
    housekeeping->Tick(t0);
    housekeeping->Tick(t0 + 1100ms);
    REQUIRE(housekeeping->exiting());

    // A finishes leaving: the listener closes and its socket goes, then its
    // teardown closes the stores while the lock is still held -- the
    // turned-away client is still waiting -- and only then is the process
    // gone, and the lock with it.
    a->server.Wait();
    CHECK_FALSE(std::filesystem::exists(socket));
    housekeeping.reset();
    a.reset();
    REQUIRE(arriving);
    CHECK_FALSE(arriving->WaitFor(0ms));  // still waiting on the lock
    exit_lock.reset();

    const bool done = arriving->WaitFor(90s);
    {
        const std::lock_guard lock(progress->mutex);
        for (const auto& line : progress->lines) UNSCOPED_INFO("progress: " << line);
    }
    REQUIRE(done);
    auto held = arriving->Get();
    REQUIRE(held.connected);
    CHECK(held.hold.ok());
    CHECK(held.spawned);
    const auto info = held.client->GetServerInfo();
    REQUIRE(info.status.ok());
    CHECK(info.info.pid() != static_cast<std::int64_t>(::getpid()));

    // The client goes first (the future holds a copy of it too): its hold
    // ends, and the server is then stopped the way an operator would.
    held = {};
    arriving.reset();
    spawned.Disarm();
    StopSpawnedServer(info.info.pid(), socket);
}

TEST_CASE("a draining server that does not hold the spawn lock is waited out, not re-probed",
          "[server_spawn][e2e][drain]") {
    // A shutdown by signal that could not take the lock (a client kept it
    // past the bounded wait) closes its gate while the lock is free. The
    // turned-away client used to take the lock at once, probe the same
    // server, be turned away again, and give up after kMaxServerHandovers
    // with its budget unspent. It now waits for that server's listener to
    // close, then reaches the next server.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    std::filesystem::create_directories(minimal::common::DataDir());
    const auto socket = minimal::common::DataDir() / "unlocked.sock";
    const std::string target = "unix://" + socket.string();

    auto a = std::make_unique<DrainingServer>(config_dir, socket);
    REQUIRE(a->server.listening());
    a->service.gate().Close();  // draining, still listening, no lock taken

    struct Progress {
        std::mutex mutex;
        std::vector<std::string> lines;
        bool Said(std::string_view text) {
            const std::lock_guard lock(mutex);
            return std::any_of(lines.begin(), lines.end(), [text](const std::string& line) {
                return line.find(text) != std::string::npos;
            });
        }
    };
    const auto progress = std::make_shared<Progress>();
    std::optional<minimal::testing::BackgroundResult<client::HeldConnection>> arriving;
    SpawnedServerGuard spawned(socket);
    spawned.Settle([&] {
        a.reset();  // its listener closes: the client goes on, or gives up
        if (arriving) (void)arriving->WaitFor(90s);
    });
    arriving.emplace([target, progress] {
        return client::ConnectAndHold(target, ColdStartOptions(),
                                      [progress](const std::string& line) {
                                          const std::lock_guard lock(progress->mutex);
                                          progress->lines.push_back(line);
                                      });
    });
    // The client says when it waits for A's listener -- after the one
    // refusal, with the lock taken. The old client never did: it probed A
    // again at once, and gave up after kMaxServerHandovers refusals while A
    // still listened, so this fails on it however slow the runner.
    const bool waiting = minimal::testing::WaitForDeadline(60s, [&] {
        return progress->Said("waiting for it to close") || arriving->WaitFor(0ms);
    });
    {
        const std::lock_guard lock(progress->mutex);
        for (const auto& line : progress->lines) UNSCOPED_INFO("progress: " << line);
    }
    REQUIRE(waiting);
    REQUIRE(progress->Said("waiting for it to close"));
    // Turned away once: waiting, not probing A again.
    CHECK(a->service.gate().refused() == 1);

    a->server.RequestShutdown();
    a->server.Wait();
    a.reset();

    REQUIRE(arriving->WaitFor(90s));
    auto held = arriving->Get();
    REQUIRE(held.connected);
    CHECK(held.hold.ok());
    CHECK(held.spawned);
    const auto info = held.client->GetServerInfo();
    REQUIRE(info.status.ok());
    held = {};
    arriving.reset();
    spawned.Disarm();
    StopSpawnedServer(info.info.pid(), socket);
}

TEST_CASE("a server that does not finish shutting down within the budget is reported as such",
          "[server_spawn][drain]") {
    minimal::testing::TempDir dir;
    SeedConfig(dir.path());
    const auto socket = dir.path() / "stuck.sock";
    const std::string target = "unix://" + socket.string();
    DrainingServer a(dir.path(), socket);
    REQUIRE(a.server.listening());
    a.service.gate().Close();  // draining for good: its listener never closes

    // The budget is what the test waits (the listener never closes), so it
    // stays short -- but the probe, the connect and the refused hold of a
    // loaded runner fit in it many times over. The outcome does not hang on
    // it anyway: turned away with none of it left is the same timeout.
    SpawnOptions options;
    options.enabled = false;
    options.startup_timeout = 5s;
    std::vector<std::string> lines;
    const auto held = client::ConnectAndHold(
        target, options, [&lines](const std::string& line) { lines.push_back(line); });
    CHECK(held.handover_timed_out);
    CHECK_FALSE(held.reachable);
    CHECK_FALSE(held.connected);
    CHECK(held.client == nullptr);
    // Not the stale draining refusal of the attempt before the wait.
    CHECK(held.hold.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.back().find("did not finish shutting down") != std::string::npos);
    // Turned away once; the rest of the budget went to waiting.
    CHECK(a.service.gate().refused() == 1);
}

TEST_CASE("a hold that failed can be tried again on the same client", "[server_spawn][drain]") {
    // A failed HoldServer used to leave its dead call registered, so every
    // later attempt was refused as "already held" although nothing was.
    minimal::testing::TempDir dir;
    SeedConfig(dir.path());
    const auto socket = dir.path() / "retry.sock";
    DrainingServer a(dir.path(), socket);
    REQUIRE(a.server.listening());
    a.service.gate().Close();

    client::SessionClient client{"unix://" + socket.string()};
    REQUIRE(client.WaitForConnected(30s));
    CHECK(client::IsServerDraining(client.HoldServer(30s)));
    CHECK(client::IsServerDraining(client.HoldServer(30s)));
    CHECK(a.service.gate().refused() == 2);
}

TEST_CASE("a SIGTERM landing as the socket appears shuts the server down, not kills it",
          "[server_spawn][e2e]") {
    // Regression: the server bound its socket -- and served calls on it --
    // before its signal watcher was armed, and until then SIGTERM kept its
    // default action. A client that had already reached the server could
    // stop it and find the process killed outright: no teardown, and the
    // socket file left behind for the next start to probe and remove. The
    // signal is sent the moment the socket file exists, the earliest a
    // client could know of the server; a clean shutdown exits 0 and takes
    // its socket with it.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    // MINIMAL_DATA_DIR, not XDG_DATA_HOME: an inherited one would win.
    ScopedEnv data_env("MINIMAL_DATA_DIR", (dir.path() / "data").string().c_str());
    const auto socket = dir.path() / "term.sock";
    const auto log = dir.path() / "server.log";

    posix_spawn_file_actions_t actions;
    REQUIRE(::posix_spawn_file_actions_init(&actions) == 0);
    struct DestroyActions {
        posix_spawn_file_actions_t& actions;
        ~DestroyActions() { ::posix_spawn_file_actions_destroy(&actions); }
    } destroy_actions{actions};
    // Both, or the server would run with its output on the test's own -- and
    // the failure messages below would show an empty log.
    REQUIRE(::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(),
                                               O_WRONLY | O_CREAT | O_TRUNC,
                                               S_IRUSR | S_IWUSR) == 0);
    REQUIRE(::posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO) == 0);
    const std::string binary = MINIMAL_SPAWN_TEST_SERVER;
    const std::string socket_arg = socket.string();
    std::vector<char*> argv{const_cast<char*>(binary.c_str()), const_cast<char*>("--listen"),
                            const_cast<char*>(socket_arg.c_str()), nullptr};
    pid_t pid = -1;
    const int spawned = ::posix_spawn(&pid, binary.c_str(), &actions, nullptr, argv.data(),
                                      environ);
    REQUIRE(spawned == 0);

    // No sleep between polls: the window is the bind to the watcher's start.
    int status = 0;
    bool exited = false;
    const auto start_deadline = std::chrono::steady_clock::now() + 60s;
    struct stat st {};
    while (::lstat(socket.c_str(), &st) != 0 && std::chrono::steady_clock::now() < start_deadline) {
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            exited = true;
            break;
        }
    }
    const auto log_text = [&log] {
        std::ifstream in(log);
        std::stringstream body;
        body << in.rdbuf();
        return body.str();
    };
    if (exited) FAIL("the server exited before binding:\n" << log_text());
    ::kill(pid, SIGTERM);

    const auto exit_deadline = std::chrono::steady_clock::now() + 60s;
    while (!exited && std::chrono::steady_clock::now() < exit_deadline) {
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            exited = true;
        } else {
            std::this_thread::sleep_for(10ms);
        }
    }
    if (!exited) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        FAIL("the server did not exit within 60s of SIGTERM:\n" << log_text());
    }
    INFO(log_text());
    CHECK_FALSE(WIFSIGNALED(status));
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK_FALSE(std::filesystem::exists(socket));
}

TEST_CASE("the socket and the directory made for it are owner-only from the bind on",
          "[server_spawn]") {
    // chmod after the bind left a window, under a permissive umask, in which
    // another local user could connect; the directory came out world-open.
    // The bind now runs under an owner-only umask, restored afterwards.
    minimal::testing::TempDir dir;
    const auto socket = dir.path() / "a" / "b" / "s.sock";  // two new dirs; short for sun_path
    SeedConfig(dir.path());
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    agent::SessionObserverRegistry observers{common::DefaultLogger()};
    session::SessionDatabase db{dir.path() / "sessions.db"};
    config::SettingsConfig settings;
    agent::AgentPresetRegistry presets{dir.path(), settings};
    agent::SessionRegistry registry{presets, rpc::FinishSessionWiring,
        plugins::HostRegistries{.tools = &tools,
                                .providers = &providers,
                                .observers = &observers},
        db, agent::LoopConfig{}, common::DefaultLogger()};
    rpc::SessionServiceImpl service{registry, db, settings, common::DefaultLogger()};

    // Restored however the test ends: a failed REQUIRE must not leave the
    // process umask at 0 for whatever runs next.
    struct ScopedUmask {
        mode_t previous = ::umask(0);
        ~ScopedUmask() { ::umask(previous); }
    } permissive;
    {
        rpc::Server server{service, socket};
        REQUIRE(server.listening());
        CHECK(::umask(0) == 0);  // the server's guard put the caller's umask back
        namespace fs = std::filesystem;
        const auto group_other = fs::perms::group_all | fs::perms::others_all;
        CHECK((fs::status(socket.parent_path()).permissions() & group_other) ==
              fs::perms::none);
        CHECK((fs::status(socket.parent_path().parent_path()).permissions() & group_other) ==
              fs::perms::none);
        CHECK((fs::symlink_status(socket).permissions() & group_other) == fs::perms::none);
    }
}

TEST_CASE("a server of another build is refused, naming both and the pid to stop",
          "[server_spawn]") {
    using Verdict = client::ServerBuildCheck::Verdict;
    const std::string local = "unix:///tmp/minimal-check.sock";
    v1::ServerInfo info;
    info.set_version("0.9.0b");
    info.set_abi_tag("Clang-old-deadbeef");
    info.set_pid(4242);
    const auto check = client::CheckServerBuild(grpc::Status::OK, info, local, false);
    REQUIRE(check.verdict == Verdict::kOther);
    CHECK(check.message.find("Clang-old-deadbeef") != std::string::npos);
    CHECK(check.message.find(common::AbiTag()) != std::string::npos);
    CHECK(check.message.find("kill 4242") != std::string::npos);

    // Same release, different build: still refused -- the rebuild-while-a-
    // server-idles case is the one the check exists for.
    info.set_version(common::Version());
    CHECK(client::CheckServerBuild(grpc::Status::OK, info, local, false).verdict == Verdict::kOther);
}

TEST_CASE("a mismatch names a way out that works: the binary when this client spawned it",
          "[server_spawn]") {
    // Regression: "kill it and run again" after a spawn only spawned the same
    // stale binary again; a remote target got a pid on another host.
    using Verdict = client::ServerBuildCheck::Verdict;
    v1::ServerInfo info;
    info.set_abi_tag("Clang-old-deadbeef");
    info.set_pid(4242);
    const auto spawned =
        client::CheckServerBuild(grpc::Status::OK, info, "unix:///tmp/x.sock", true);
    REQUIRE(spawned.verdict == Verdict::kOther);
    CHECK(spawned.message.find("rebuild or reinstall minimal-server") != std::string::npos);
    CHECK(spawned.message.find("kill") == std::string::npos);

    const auto remote = client::CheckServerBuild(grpc::Status::OK, info, "dns:///host:7000", false);
    REQUIRE(remote.verdict == Verdict::kOther);
    CHECK(remote.message.find("kill") == std::string::npos);
    CHECK(remote.message.find("dns:///host:7000") != std::string::npos);
}

TEST_CASE("a server older than GetServerInfo is refused; a failure to ask is only a warning",
          "[server_spawn]") {
    using Verdict = client::ServerBuildCheck::Verdict;
    const v1::ServerInfo empty;
    const auto old = client::CheckServerBuild(grpc::Status(grpc::StatusCode::UNIMPLEMENTED, ""),
                                              empty, "unix:///tmp/old.sock", false);
    REQUIRE(old.verdict == Verdict::kOther);
    CHECK(old.message.find("older build") != std::string::npos);
    CHECK(old.message.find("lsof -t '/tmp/old.sock'") != std::string::npos);

    // Regression: an auth refusal or a missed deadline was refused as a
    // version problem, with --allow-version-mismatch offered as the cure.
    const auto auth = client::CheckServerBuild(
        grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "bad token"), empty, "unix:///tmp/a.sock",
        false);
    CHECK(auth.verdict == Verdict::kUnverified);
    CHECK(auth.message.find("credentials") != std::string::npos);
    CHECK(client::CheckServerBuild(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, ""), empty,
                                   "unix:///tmp/a.sock", false)
              .verdict == Verdict::kUnverified);
}

TEST_CASE("a client with no server spawns one, uses it, and the server exits on its own",
          "[server_spawn][e2e]") {
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);

    const std::string target =
        "unix://" + (minimal::common::DataDir() / "spawn-test.sock").string();
    const auto socket_path = minimal::common::DataDir() / "spawn-test.sock";

    std::vector<std::string> progress;
    const SpawnOptions options = ColdStartOptions();
    // Surface every progress line with the failure: a spawn probe that times
    // out is diagnosed by the LINES IT PRINTED (which startup step stalled),
    // and the test's TempDir -- with the server's own spawn log -- is already
    // gone by the time the failure is read.
    Liveness liveness;
    const bool up = EnsureServerRunning(
        target, options, [&](const std::string& line) { progress.push_back(line); }, nullptr,
        &liveness.fd);
    for (const auto& line : progress) UNSCOPED_INFO("progress: " << line);
    if (!up) {
        // The spawned server's own diagnostics: it logs startup, bind and
        // sanity-check failures to server-spawn.log under the data dir. Copy
        // the tail into the report before the TempDir's destructor deletes it.
        std::ifstream spawn_log(minimal::client::SpawnedServerLogPath());
        if (spawn_log) {
            std::string line;
            while (std::getline(spawn_log, line)) UNSCOPED_INFO("server: " << line);
        } else {
            UNSCOPED_INFO("no server-spawn log at " << minimal::client::SpawnedServerLogPath());
        }
    }
    REQUIRE(up);

    // Listening: a real client reaches it. (The socket file alone would not
    // prove serving -- it exists exactly once the bind happened, but the probe
    // inside EnsureServerRunning already asserts the transport, so this is the
    // RPC layer coming up behind it.)
    {
        client::SessionClient client{target};
        REQUIRE(client.WaitForConnected(30s));
        // Empty project_root requires include_all_dirs (the server refuses the
        // empty-root listing by design).
        client::SessionClient::ListSessionsOptions list_options;
        list_options.include_all_dirs = true;
        CHECK(client.ListSessions(list_options).status.ok());
        CHECK(std::filesystem::exists(socket_path));
    }  // gone before the wait: nothing of this test's stays connected
    ::close(std::exchange(liveness.fd, -1));

    // The client goes away; nothing holds the server, so it exits once
    // server.idle_grace_ms has passed -- the self-cleanup half of the
    // contract. The socket file's removal is the observable.
    bool exited = false;
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (!std::filesystem::exists(socket_path, ec)) {
            exited = true;
            break;
        }
        std::this_thread::sleep_for(200ms);
    }
    CHECK(exited);

    // And the diagnostics land where the failure path says they do.
    CHECK(std::filesystem::exists(minimal::client::SpawnedServerLogPath()));

}

TEST_CASE("a server whose spawner quits before calling it exits without awaiting it",
          "[server_spawn][e2e]") {
    // The bug: `minimal` quit (ctrl+c) while the server it started was
    // still coming up, and the server waited kFirstClientWait (30 s) for a
    // client that was gone. The spawner's end of the liveness pipe closes
    // with it -- here when EnsureServerRunning returns, no liveness asked
    // for -- and the server stops waiting. The reason it logs is the proof:
    // a server that waited out the 30 s logs that no client arrived.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    const auto socket_path = minimal::common::DataDir() / "spawner-gone.sock";
    const std::string target = "unix://" + socket_path.string();

    bool spawned = false;
    REQUIRE(EnsureServerRunning(target, ColdStartOptions(), {}, &spawned));
    CHECK(spawned);

    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::filesystem::exists(socket_path) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(100ms);
    }
    CHECK_FALSE(std::filesystem::exists(socket_path));
    std::ifstream log_file(minimal::common::DataDir() / "minimal.log");
    const std::string log((std::istreambuf_iterator<char>(log_file)),
                          std::istreambuf_iterator<char>());
    INFO(log);
    CHECK(log.find("left before calling it") != std::string::npos);
    CHECK(log.find("no client arrived") == std::string::npos);
}

TEST_CASE("back-to-back clients reuse one server within the grace; it exits after the last",
          "[server_spawn][e2e]") {
    // `minimal run` in a loop: each run holds the server while it runs, and
    // the next one, arriving within server.idle_grace_ms, finds it still
    // there instead of paying a cold start. The grace is widened here only so
    // a loaded runner's gap between the two clients cannot outlast it.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    std::ofstream(config_dir / "settings.json")
        << R"({"default_agent_preset": "main", "default_model": "main/test-model",)"
           R"( "server": {"idle_grace_ms": 5000}})";
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    const auto socket_path = minimal::common::DataDir() / "reuse.sock";
    const std::string target = "unix://" + socket_path.string();

    const auto run = [&target](bool& spawned) {
        Liveness liveness;  // until the hold is in, as ConnectAndHold keeps it
        REQUIRE(EnsureServerRunning(target, ColdStartOptions(), {}, &spawned, &liveness.fd));
        client::SessionClient client{target};
        REQUIRE(client.WaitForConnected(30s));
        REQUIRE(client.HoldServer(30s).ok());
        const auto info = client.GetServerInfo();
        REQUIRE(info.status.ok());
        return info.info.pid();
    };
    bool first_spawned = false;
    bool second_spawned = false;
    const auto first_pid = run(first_spawned);
    const auto second_pid = run(second_spawned);
    CHECK(first_spawned);
    CHECK_FALSE(second_spawned);
    CHECK(second_pid == first_pid);

    // Nothing holds it any more: it goes, removing its socket.
    const auto deadline = std::chrono::steady_clock::now() + 60s;
    while (std::filesystem::exists(socket_path) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(100ms);
    }
    CHECK_FALSE(std::filesystem::exists(socket_path));
}

TEST_CASE("a spawned server that fails at startup is reported at once, with its reason",
          "[server_spawn][e2e]") {
    // The server is double-forked, so its exit used to be invisible: the
    // client polled the socket for the whole startup timeout and only then
    // pointed at the log. The liveness pipe makes the exit an EOF.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    std::ofstream(config_dir / "settings.json") << R"({"compaction": "oops"})";
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    const std::string target =
        "unix://" + (minimal::common::DataDir() / "spawn-fail.sock").string();

    std::vector<std::string> progress;
    const SpawnOptions options = ColdStartOptions();
    bool spawned = false;
    const auto started = std::chrono::steady_clock::now();
    const bool up = EnsureServerRunning(
        target, options, [&](const std::string& line) { progress.push_back(line); }, &spawned);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    for (const auto& line : progress) UNSCOPED_INFO("progress: " << line);

    CHECK_FALSE(up);
    CHECK(spawned);
    CHECK(elapsed < options.startup_timeout / 2);
    std::string all;
    for (const auto& line : progress) all += line + "\n";
    CHECK(all.find("exited during startup") != std::string::npos);
    CHECK(all.find("settings.json: compaction: must be an object") != std::string::npos);
}

TEST_CASE("two clients finding no server at once spawn one, and both reach it",
          "[server_spawn][e2e]") {
    // Unserialized, both spawned: the second server died on plugins.db's lock
    // and its client reported a failed start beside a server coming up.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    const auto socket_path = minimal::common::DataDir() / "spawn-race.sock";
    const std::string target = "unix://" + socket_path.string();

    struct Outcome {
        bool up = false;
        bool spawned = false;
        std::vector<std::string> progress;
        Liveness liveness;  // the spawner's, kept until the server is stopped below
    };
    Outcome first, second;
    const auto run = [&target](Outcome& out) {
        out.up = EnsureServerRunning(
            target, ColdStartOptions(),
            [&out](const std::string& line) { out.progress.push_back(line); }, &out.spawned,
            &out.liveness.fd);
    };
    std::thread a(run, std::ref(first));
    std::thread b(run, std::ref(second));
    a.join();
    b.join();
    for (const auto& line : first.progress) UNSCOPED_INFO("first: " << line);
    for (const auto& line : second.progress) UNSCOPED_INFO("second: " << line);

    CHECK(first.up);
    CHECK(second.up);
    CHECK(first.spawned != second.spawned);

    // Stop it rather than wait out its idle exit.
    client::SessionClient client{target};
    REQUIRE(client.WaitForConnected(30s));
    const auto info = client.GetServerInfo();
    REQUIRE(info.status.ok());
    ::kill(static_cast<pid_t>(info.info.pid()), SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::filesystem::exists(socket_path) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(100ms);
    }
}

TEST_CASE("a missing or stale socket is judged at once, not after the probe timeout",
          "[server_spawn]") {
    // Regression (cold start): the first probe was a gRPC WaitForConnected,
    // which retries a dead target until its 2 s deadline -- paid by every
    // cold start, and a second time under the spawn lock when a crashed
    // server had left its socket file behind.
    minimal::testing::TempDir dir;
    SpawnOptions options;
    options.enabled = false;

    const std::string missing = "unix://" + (dir.path() / "missing.sock").string();
    auto started = std::chrono::steady_clock::now();
    CHECK_FALSE(EnsureServerRunning(missing, options));
    CHECK(std::chrono::steady_clock::now() - started < client::kServerProbeTimeout / 2);

    const auto stale = dir.path() / "stale.sock";
    MakeStaleSocket(stale);
    started = std::chrono::steady_clock::now();
    CHECK_FALSE(EnsureServerRunning("unix://" + stale.string(), options));
    CHECK(std::chrono::steady_clock::now() - started < client::kServerProbeTimeout / 2);
}

TEST_CASE("a just-spawned server older than the version check comes with a way to stop it",
          "[server_spawn]") {
    // A server older than GetServerInfo has no pid to report, so the client
    // that started it cannot stop it: the message says how.
    const auto check = client::CheckServerBuild(grpc::Status(grpc::StatusCode::UNIMPLEMENTED, ""),
                                                v1::ServerInfo{}, "unix:///tmp/old.sock", true);
    REQUIRE(check.verdict == client::ServerBuildCheck::Verdict::kOther);
    CHECK(check.message.find("rebuild or reinstall minimal-server") != std::string::npos);
    CHECK(check.message.find("lsof -t '/tmp/old.sock'") != std::string::npos);
}

TEST_CASE("waiting on another client's spawn and our own share one startup budget",
          "[server_spawn][e2e]") {
    // Regression: the spawn-lock wait and the spawn poll each had a full
    // startup_timeout, so a waited-on lock plus a spawn could take twice the
    // budget the failure message named.
    minimal::testing::TempDir dir;
    const auto script = dir.path() / "never-binds";
    {
        std::ofstream out(script);
        // Holds the liveness pipe (fd 3) without ever binding: neither
        // "exited" nor "up" -- only the deadline ends the wait.
        out << "#!/bin/sh\nexec sleep 6\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", script.string().c_str());
    const auto socket_path = dir.path() / "budget.sock";
    const std::string target = "unix://" + socket_path.string();

    // Another client holds the spawn lock for most of the budget.
    const int lock_fd =
        ::open((socket_path.string() + ".spawn.lock").c_str(), O_RDWR | O_CREAT, 0600);
    REQUIRE(lock_fd >= 0);
    REQUIRE(::flock(lock_fd, LOCK_EX) == 0);
    std::thread holder([lock_fd] {
        std::this_thread::sleep_for(1500ms);
        ::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    });

    SpawnOptions options;
    options.startup_timeout = 2s;
    std::vector<std::string> progress;
    bool spawned = false;
    const auto started = std::chrono::steady_clock::now();
    const bool up = EnsureServerRunning(
        target, options, [&](const std::string& line) { progress.push_back(line); }, &spawned);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    holder.join();
    for (const auto& line : progress) UNSCOPED_INFO("progress: " << line);

    CHECK_FALSE(up);
    CHECK(spawned);   // the lock came free inside the budget
    // One budget: ~2 s. Two would be at least 1.5 + 2.
    CHECK(elapsed < 3s);
    std::string all;
    for (const auto& line : progress) all += line + "\n";
    CHECK(all.find("did not become reachable within 2s") != std::string::npos);
}

TEST_CASE("a budget spent with no other client's start in sight does not blame one",
          "[server_spawn]") {
    // The post-lock deadline said "the other client's server start did not
    // finish" though the lock was free at once: no other client was there.
    minimal::testing::TempDir dir;
    const auto script = dir.path() / "never-run";
    {
        std::ofstream out(script);
        out << "#!/bin/sh\nexit 1\n";
    }
    std::filesystem::permissions(script, std::filesystem::perms::owner_all);
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", script.string().c_str());
    const std::string target = "unix://" + (dir.path() / "spent.sock").string();

    SpawnOptions options;
    options.startup_timeout = 0ms;   // spent before the lock is reached
    std::vector<std::string> progress;
    bool spawned = false;
    CHECK_FALSE(EnsureServerRunning(
        target, options, [&](const std::string& line) { progress.push_back(line); }, &spawned));
    CHECK_FALSE(spawned);
    std::string all;
    for (const auto& line : progress) all += line + "\n";
    INFO(all);
    CHECK(all.find("other client") == std::string::npos);
    CHECK(all.find("none was started") != std::string::npos);
}

TEST_CASE("a stale socket file is spawned over, not waited on", "[server_spawn][e2e]") {
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    std::filesystem::create_directories(minimal::common::DataDir());
    const auto socket_path = minimal::common::DataDir() / "spawn-stale.sock";
    const std::string target = "unix://" + socket_path.string();
    MakeStaleSocket(socket_path);

    std::vector<std::string> progress;
    bool spawned = false;
    Liveness liveness;
    const bool up = EnsureServerRunning(
        target, ColdStartOptions(), [&](const std::string& line) { progress.push_back(line); },
        &spawned, &liveness.fd);
    for (const auto& line : progress) UNSCOPED_INFO("progress: " << line);
    REQUIRE(up);
    CHECK(spawned);

    client::SessionClient client{target};
    REQUIRE(client.WaitForConnected(30s));
    const auto info = client.GetServerInfo();
    REQUIRE(info.status.ok());
    ::kill(static_cast<pid_t>(info.info.pid()), SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (std::filesystem::exists(socket_path) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(100ms);
    }
}

TEST_CASE("a stop hint never names pid 0, and quotes the socket for the shell",
          "[server_spawn]") {
    // `kill 0` signals the user's whole process group; a socket path with a
    // space or a quote must stay one shell word.
    using Verdict = client::ServerBuildCheck::Verdict;
    v1::ServerInfo info;
    info.set_abi_tag("Clang-old-deadbeef");   // pid unset: 0
    const auto check = client::CheckServerBuild(grpc::Status::OK, info,
                                                "unix:///tmp/my dir/it's.sock", false);
    REQUIRE(check.verdict == Verdict::kOther);
    CHECK(check.message.find("kill 0") == std::string::npos);
    CHECK(check.message.find("kill $(lsof -t '/tmp/my dir/it'\\''s.sock')") != std::string::npos);
}

TEST_CASE("a tab whose server was killed reconnects to the one its client starts, resumed",
          "[server_spawn][e2e][reconnect]") {
    // The whole path against the real binary: SIGKILL, the stale socket left
    // behind, the respawn (ReconnectServer, what the TUI's recovery runs),
    // the hold taken again, and the session resumed from the store.
    minimal::testing::TempDir dir;
    const auto config_dir = dir.path() / "config";
    SeedConfig(config_dir);
    std::filesystem::create_directories(dir.path() / "work");
    ScopedEnv config_env("MINIMAL_CONFIG_DIR", config_dir.string().c_str());
    ScopedEnv data_env("XDG_DATA_HOME", dir.path().string().c_str());
    ScopedEnv server_env("MINIMAL_SERVER_BIN", MINIMAL_SPAWN_TEST_SERVER);
    const auto socket_path = minimal::common::DataDir() / "reconnect.sock";
    const std::string target = "unix://" + socket_path.string();

    Liveness liveness;  // until the hold is in, as ConnectAndHold keeps it
    REQUIRE(EnsureServerRunning(target, ColdStartOptions(), {}, nullptr, &liveness.fd));
    auto session_client = std::make_shared<client::SessionClient>(target);
    REQUIRE(session_client->WaitForConnected(30s));
    REQUIRE(session_client->HoldServer(30s).ok());
    ::close(std::exchange(liveness.fd, -1));
    const auto first = session_client->GetServerInfo();
    REQUIRE(first.status.ok());
    client::SessionClient::CreateOptions opts;
    opts.project_root = (dir.path() / "work").string();
    opts.agent_preset = "main";
    const auto created = session_client->CreateSession(opts);
    REQUIRE(created.status.ok());

    std::int64_t second_pid = 0;
    {
        client::AppState app(session_client);
        app.SetServerRecovery([&session_client, &target] {
            return client::ReconnectServer(*session_client, target, ColdStartOptions());
        });
        const auto tab = app.AttachTab(created.session_id, client::AttachMode::kDriver);
        REQUIRE_FALSE(tab.empty());
        const auto attached = [&app, &tab] {
            for (const auto& snapshot : app.GetAllTabs()) {
                if (snapshot.tab_id == tab) return snapshot.has_session;
            }
            return false;
        };
        REQUIRE(minimal::testing::WaitForDeadline(30s, attached));

        REQUIRE(::kill(static_cast<pid_t>(first.info.pid()), SIGKILL) == 0);
        REQUIRE(minimal::testing::WaitForDeadline(30s, [&] { return app.TabReconnecting(tab); }));
        REQUIRE(app.ReconnectSlots(std::chrono::steady_clock::now() + std::chrono::hours(1)));
        REQUIRE(minimal::testing::WaitForDeadline(90s, [&] {
            return !app.TabReconnecting(tab) && attached();
        }));

        const auto second = session_client->GetServerInfo();
        REQUIRE(second.status.ok());
        second_pid = second.info.pid();
        CHECK(second_pid != first.info.pid());
        const auto found = session_client->GetSession(created.session_id);
        REQUIRE(found.status.ok());
        CHECK(found.summary.is_live());
    }
    // Ours: stopped rather than left to its idle exit past the temp dir.
    if (second_pid > 0) ::kill(static_cast<pid_t>(second_pid), SIGTERM);
}
