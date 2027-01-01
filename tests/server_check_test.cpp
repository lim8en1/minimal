// `minimal-server --check` against the REAL binary: it answers whether the
// config and plugins would serve, and changes nothing while answering -- no
// rewritten plugins.json, no plugin store, no session database (each of which
// a running server holds locked, and a fresh install would have created), no
// log file. The session database it does look at, read-only.

#include <sys/wait.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

#include "minimal/session/session_database.hpp"
#include "minimal/testing/temp_dir.hpp"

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

TEST_CASE("minimal-server refuses --dry-run without --migrate-config", "[server_check][e2e]") {
    // Accepted alone, it started serving: the opposite of a dry run.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    SeedConfig(config);
    const std::string listen = "--listen '" + (dir.path() / "s.sock").string() + "'";
    const int code =
        RunServer(config, dir.path() / "data", "--dry-run " + listen, dir.path() / "x.log");
    CHECK(code == 2);
    CHECK(Slurp(dir.path() / "x.log").find("--dry-run goes with --migrate-config") !=
          std::string::npos);
    CHECK_FALSE(std::filesystem::exists(dir.path() / "s.sock"));
}

TEST_CASE("minimal-server --listen does not take a flag as its path", "[server_check][e2e]") {
    // `--listen --check` started a server on a socket named "--check".
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    SeedConfig(config);
    const int code = RunServer(config, dir.path() / "data", "--listen --check", dir.path() / "x.log");
    CHECK(code == 2);
    CHECK(Slurp(dir.path() / "x.log").find("--listen needs a socket path") != std::string::npos);
}

TEST_CASE("minimal-server --migrate-config with no plugin loaded skips only the permission half",
          "[server_check][e2e]") {
    // With no plugin's spec to carry them onto, every rule read as governing
    // nothing: dropped, and permissions.json retired. That half is skipped
    // with a warning naming the plugin records; the rest still runs.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    SeedConfig(config);
    // An entry with a typo: no plugin loads, and the file itself is still
    // one the migration can read.
    std::ofstream(config / "plugins.json")
        << R"({"plugins": [{"file": "tools-bash.so", "enabeld": true}]})";
    const std::string permissions = R"({"per_tool_overrides": {"bash": "deny"}})";
    std::ofstream(config / "permissions.json") << permissions;
    const int code =
        RunServer(config, dir.path() / "data", "--migrate-config", dir.path() / "x.log");
    const std::string log = Slurp(dir.path() / "x.log");
    INFO(log);
    CHECK(code == 0);
    // Said once -- the report's note -- not again by the server beside it.
    const std::string skipped = "the permission migration was skipped";
    REQUIRE(log.find(skipped) != std::string::npos);
    CHECK(log.find(skipped) == log.rfind(skipped));
    CHECK(log.find("permission migration is skipped") == std::string::npos);
    CHECK(log.find("enabeld") != std::string::npos);  // the problem, listed
    CHECK(Slurp(config / "permissions.json") == permissions);
    CHECK_FALSE(std::filesystem::exists(config / "permissions.json.pre-migrate"));
}

TEST_CASE("minimal-server --migrate-config --dry-run writes no file", "[server_check][e2e]") {
    // Startup still rewrote plugins.json and opened the data dir's log.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    std::filesystem::create_directories(data / "minimal");
    const int code = RunServer(config, data, "--migrate-config --dry-run", dir.path() / "x.log");
    INFO(Slurp(dir.path() / "x.log"));
    CHECK(code == 0);
    CHECK_FALSE(std::filesystem::exists(config / "plugins.json"));
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "minimal.log"));
}

TEST_CASE("a server whose config cannot start creates no session database",
          "[server_check][e2e]") {
    // The database is opened only once the checks passed: opening creates,
    // migrates and sweeps it under its lock, for a server that then exits.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    std::ofstream(config / "settings.json") << R"({"compaction": "oops"})";
    std::filesystem::create_directories(data / "minimal");

    const std::string listen = "--listen '" + (dir.path() / "s.sock").string() + "'";
    const int code = RunServer(config, data, listen, dir.path() / "server.log");
    INFO(Slurp(dir.path() / "server.log"));
    CHECK(code == 1);
    CHECK_FALSE(std::filesystem::exists(data / "minimal" / "sessions.db"));
}

TEST_CASE("minimal-server --check reports a session database newer than this binary",
          "[server_check][e2e]") {
    // A real start refuses this database; --check used to skip the database
    // and answer 0. Read-only: the file is left byte for byte, with no lock
    // file and no WAL side files beside it.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    const auto db_path = data / "minimal" / "sessions.db";
    std::filesystem::create_directories(db_path.parent_path());
    {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
        REQUIRE(sqlite3_exec(raw, "CREATE TABLE t (x); PRAGMA user_version = 999;", nullptr,
                             nullptr, nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    const auto before = Slurp(db_path);

    const int code = RunServer(config, data, "--check", dir.path() / "check.log");
    const auto log = Slurp(dir.path() / "check.log");
    INFO(log);
    CHECK(code == 1);
    CHECK(log.find("newer than this binary") != std::string::npos);
    CHECK(Slurp(db_path) == before);
    for (const char* side : {"-wal", "-shm", ".lock"}) {
        CHECK_FALSE(std::filesystem::exists(db_path.string() + side));
    }
}

TEST_CASE("minimal-server --check reads the session database beside a live holder",
          "[server_check][e2e]") {
    // The holder here is this process: the database open with its writer lock
    // and WAL files, as a running server keeps it. --check must neither need
    // the lock nor disturb it.
    minimal::testing::TempDir dir;
    const auto config = dir.path() / "config";
    const auto data = dir.path() / "data";
    SeedConfig(config);
    const auto db_path = data / "minimal" / "sessions.db";
    std::filesystem::create_directories(db_path.parent_path());
    minimal::session::SessionDatabase live(db_path);
    const auto id = live.CreateSession("", "/p", "main").session_id;

    const int code = RunServer(config, data, "--check", dir.path() / "check.log");
    INFO(Slurp(dir.path() / "check.log"));
    CHECK(code == 0);
    CHECK(live.GetSession(id).has_value());  // still ours, still writable
    CHECK(live.UpdateSessionName(id, "renamed"));
}
