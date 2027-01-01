#include "minimal/client/config_file_io.hpp"

#include <filesystem>
#include <fstream>

#include <sys/stat.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "minimal/testing/temp_dir.hpp"

namespace minimal::client {

namespace {

// Permission-based tests are meaningless run as root: root bypasses POSIX
// read permission checks entirely, so a chmod-000'd file would still open
// fine and the test would spuriously pass regardless of whether the
// production code distinguishes "unreadable" from "empty" correctly.
bool RunningAsRoot() { return ::geteuid() == 0; }

}  // namespace

TEST_CASE("TryReadConfigFile reads a normal file's contents") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "f.json";
    {
        std::ofstream out(path);
        out << R"({"a": 1})";
    }
    std::string contents;
    CHECK(TryReadConfigFile(path, &contents));
    CHECK(contents == R"({"a": 1})");
}

TEST_CASE("TryReadConfigFile fails, not silently empties, on an unreadable file") {
    if (RunningAsRoot()) {
        WARN("skipped: running as root, which bypasses POSIX read permissions");
        return;
    }
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "f.json";
    {
        std::ofstream out(path);
        out << R"({"a": 1})";
    }
    std::filesystem::permissions(path, std::filesystem::perms::none);
    std::string contents = "unchanged";
    CHECK_FALSE(TryReadConfigFile(path, &contents));
    // The out-param contract: a failed read must not clobber what the
    // caller already had (TryReadConfigFile returns before touching *out).
    CHECK(contents == "unchanged");
    std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write);
}

TEST_CASE("TryReadConfigFile fails on a directory and on a file over its cap") {
    // A read that stops early must not come back as a short, "successful"
    // read: callers rewrite the file from what they got.
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    std::string contents = "unchanged";
    CHECK_FALSE(TryReadConfigFile(dir, &contents));
    const auto path = dir / "big.json";
    {
        std::ofstream out(path);
        out << std::string(64, 'x');
    }
    CHECK_FALSE(TryReadConfigFile(path, &contents, 16));
    CHECK(contents == "unchanged");
    CHECK(TryReadConfigFile(path, &contents, 64));
    CHECK(contents.size() == 64);
}

TEST_CASE("TryReadConfigFile refuses a FIFO without waiting for a writer") {
    // Opening a FIFO for reading blocks until a writer appears: a config
    // path that is one used to hang startup instead of failing.
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "f.json";
    REQUIRE(::mkfifo(path.c_str(), 0600) == 0);
    std::string contents;
    CHECK_FALSE(TryReadConfigFile(path, &contents));
}

TEST_CASE("WriteConfigFileAtomic creates a fresh file") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "f.json";
    CHECK(WriteConfigFileAtomic(path, R"({"theme": "dark"})"));
    std::string contents;
    REQUIRE(TryReadConfigFile(path, &contents));
    CHECK(contents == R"({"theme": "dark"})");
    CHECK_FALSE(std::filesystem::exists(dir / "f.json.tmp"));
}

TEST_CASE("WriteConfigFileAtomic overwrites an existing file and leaves no tmp sibling") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "f.json";
    {
        std::ofstream out(path);
        out << "old contents";
    }
    CHECK(WriteConfigFileAtomic(path, "new contents"));
    std::string contents;
    REQUIRE(TryReadConfigFile(path, &contents));
    CHECK(contents == "new contents");
    CHECK_FALSE(std::filesystem::exists(dir / "f.json.tmp"));
}

}  // namespace minimal::client
