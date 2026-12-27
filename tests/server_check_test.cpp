// `minimal-server --check` against the REAL binary: it answers whether the
// config and plugins would serve, and changes nothing while answering -- no
// rewritten plugins.json, no plugin store, no session database (each of which
// a running server holds locked, and a fresh install would have created), no
// log file. It does not open the session database, so it cannot vouch for it.

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "temp_dir.hpp"

namespace {

#ifndef MINIMAL_SPAWN_TEST_SERVER
#error "MINIMAL_SPAWN_TEST_SERVER must name the built minimal-server binary"
#endif

void SeedConfig(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir / "agents");
    std::ofstream(dir / "providers.json")
        << R"({"providers": {"main": {"backend": "openai", "url": "http://127.0.0.1:9/v1",)"
           R"( "api_key": "test", "models": {"test-model": {}}}}})";
    std::ofstream(dir / "settings.json")
        << R"({"default_agent_preset": "main", "default_model": "main/test-model"})";
    std::ofstream(dir / "agents/main.md")
        << "---\nname: main\nmodel: main/test-model\n---\nYou help.\n";
}

// The binary's exit status (run with `args`), its output in `log`.
int RunServer(const std::filesystem::path& config, const std::filesystem::path& data,
              const std::string& args, const std::filesystem::path& log) {
    // MINIMAL_DATA_DIR, not XDG_DATA_HOME: it takes precedence, so an
    // inherited one would send the server's files elsewhere and every
    // "nothing was written" assertion below would pass vacuously.
    const std::string command = "MINIMAL_CONFIG_DIR='" + config.string() +
                                "' MINIMAL_DATA_DIR='" + (data / "minimal").string() + "' '" +
                                MINIMAL_SPAWN_TEST_SERVER + "' " + args + " > '" + log.string() +
                                "' 2>&1";
    const int status = std::system(command.c_str());
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string Slurp(const std::filesystem::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("minimal-server --check answers without writing a file or taking a lock", "[server_check][e2e]") {
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    std::filesystem::create_directories(data / "minimal");

    const int code = RunServer(config, data, "--check", dir.path() / "check.log");
    INFO(Slurp(dir.path() / "check.log"));
    CHECK(code == 0);
    CHECK_FALSE(std::filesystem::exists(config / "plugins.json"));
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "plugins.db"));
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "sessions.db"));
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "minimal.log"));
}

TEST_CASE("minimal-server refuses --check together with --migrate-config",
          "[server_check][e2e]") {
    // --check writes nothing; a migration rewrites the config dir.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    SeedConfig(config);
    const auto before = Slurp(config / "settings.json");
    const int code =
        RunServer(config, dir.path() / "data", "--check --migrate-config", dir.path() / "x.log");
    CHECK(code == 2);
    CHECK(Slurp(dir.path() / "x.log").find("separate runs") != std::string::npos);
    CHECK(Slurp(config / "settings.json") == before);
}

TEST_CASE("a server whose config cannot start creates no session database",
          "[server_check][e2e]") {
    // The database is opened only once the checks passed: opening creates,
    // migrates and sweeps it under its lock, for a server that then exits.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    std::ofstream(config / "settings.json") << R"({"memory": "oops"})";
    std::filesystem::create_directories(data / "minimal");

    const std::string listen = "--listen '" + (dir.path() / "s.sock").string() + "'";
    const int code = RunServer(config, data, listen, dir.path() / "server.log");
    INFO(Slurp(dir.path() / "server.log"));
    CHECK(code == 1);
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "sessions.db"));
}
