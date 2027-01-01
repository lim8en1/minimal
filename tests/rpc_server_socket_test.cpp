// rpc::Server's ownership of its socket path: it deletes only a dead socket
// it finds there at start, and only the socket it bound itself at exit.

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/llm/provider_factory_registry.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// The smallest real service a Server can front: nothing here is ever called,
// only the transport and the socket file matter.
struct ServiceFixture {
    explicit ServiceFixture(const std::filesystem::path& dir)
        : seeded{Seed(dir)},
          db{dir / "sessions.db"},
          presets{dir, settings},
          registry{presets, rpc::FinishSessionWiring,
                   plugins::HostRegistries{
                       .tools = &tools, .providers = &providers, .observers = &observers},
                   db, agent::LoopConfig{}, common::DefaultLogger()},
          service{registry, db, settings, common::DefaultLogger()} {}

    // The preset registry's floor, as every fixture gives it: one provider,
    // one agents/*.md naming it.
    static bool Seed(const std::filesystem::path& dir) {
        std::filesystem::create_directories(dir / "agents");
        std::ofstream(dir / "providers.json")
            << R"({"providers": {"main": {"backend": "openai", "url": "http://127.0.0.1:9/v1",)"
               R"( "models": {"test-model": {}}}}})";
        std::ofstream(dir / "agents" / "main.md")
            << "---\nname: main\nmodel: main/test-model\n---\nYou help.\n";
        return true;
    }

    bool seeded;
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    agent::SessionObserverRegistry observers{common::DefaultLogger()};
    session::SessionDatabase db;
    config::SettingsConfig settings;
    agent::AgentPresetRegistry presets;
    agent::SessionRegistry registry;
    rpc::SessionServiceImpl service;
};

}  // namespace

TEST_CASE("a Server removes the socket it bound, and only that one", "[rpc_server]") {
    minimal::testing::TempDir dir;
    ServiceFixture fixture(dir.path());
    const auto socket = dir.path() / "own.sock";

    SECTION("its own socket goes with it") {
        { rpc::Server server{fixture.service, socket, 100ms}; REQUIRE(server.listening()); }
        CHECK_FALSE(std::filesystem::exists(socket));
    }
    SECTION("a replacement bound at the same path during teardown survives") {
        // Regression: ~Server unlinked the path unconditionally, deleting the
        // live socket of a server a client spawned while this one wound down
        // (gRPC stops listening -- and drops its own socket file -- at the
        // start of Shutdown; the process then takes seconds to exit).
        auto old_server = std::make_unique<rpc::Server>(fixture.service, socket, 100ms);
        REQUIRE(old_server->listening());
        old_server->Shutdown();

        minimal::testing::TempDir other_dir;
        ServiceFixture other(other_dir.path());
        rpc::Server replacement{other.service, socket, 100ms};
        REQUIRE(replacement.listening());
        old_server.reset();
        CHECK(std::filesystem::exists(socket));
    }
}

TEST_CASE("a regular file at the listen path is reported, never deleted", "[rpc_server]") {
    // Regression: connect() on a regular file fails like a dead socket, and the
    // stale-socket sweep deleted the user's file.
    minimal::testing::TempDir dir;
    ServiceFixture fixture(dir.path());
    const auto path = dir.path() / "not-a-socket";
    std::ofstream(path) << "keep me";

    rpc::Server server{fixture.service, path, 100ms};
    CHECK_FALSE(server.listening());
    CHECK(server.listen_problem().find("not a socket") != std::string::npos);
    REQUIRE(std::filesystem::exists(path));
    std::ifstream in(path);
    std::stringstream body;
    body << in.rdbuf();
    CHECK(body.str() == "keep me");
}

TEST_CASE("an unreadable socket directory is reported through listening(), not thrown",
          "[rpc_server]") {
    if (::geteuid() == 0) SKIP("root reads any directory");
    minimal::testing::TempDir dir;
    ServiceFixture fixture(dir.path());
    const auto locked = dir.path() / "locked";
    std::filesystem::create_directories(locked);
    std::filesystem::permissions(locked, std::filesystem::perms::none);

    std::unique_ptr<rpc::Server> server;
    CHECK_NOTHROW(server = std::make_unique<rpc::Server>(fixture.service, locked / "x.sock", 100ms));
    CHECK((server != nullptr && !server->listening()));
    CHECK(server->listen_problem().find("cannot create it in") != std::string::npos);
    server.reset();
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
}

TEST_CASE("a stale socket left by a crashed server is replaced at start", "[rpc_server]") {
    minimal::testing::TempDir dir;
    ServiceFixture fixture(dir.path());
    const auto socket = dir.path() / "stale.sock";
    {
        // What a crashed server leaves: a bound socket nobody listens on.
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, socket.c_str(), socket.native().size() + 1);
        REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
        ::close(fd);
    }
    rpc::Server server{fixture.service, socket, 100ms};
    CHECK(server.listening());
    CHECK(server.listen_problem().empty());
}
