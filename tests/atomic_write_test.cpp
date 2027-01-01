#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <sstream>

#include "minimal/common/atomic_write.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;

namespace {

std::string ReadBack(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::size_t CountEntries(const std::filesystem::path& dir) {
    std::size_t n = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++n;
    }
    return n;
}

}  // namespace

TEST_CASE("creates a new file and reports it as created", "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "new.txt";

    const auto outcome = common::write_file(path, "hello");

    REQUIRE(outcome.ok);
    CHECK(outcome.created);
    CHECK(outcome.bytes_written == 5);
    CHECK(ReadBack(path) == "hello");
}

TEST_CASE("overwrites an existing file and reports it as not created", "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "existing.txt";
    { std::ofstream(path) << "old content that is longer"; }

    const auto outcome = common::write_file(path, "new");

    REQUIRE(outcome.ok);
    CHECK_FALSE(outcome.created);
    CHECK(ReadBack(path) == "new");  // fully replaced, not partially overwritten
}

TEST_CASE("leaves no temp files behind on success", "[atomic_write]") {
    // The staging file lives in the target's directory (so rename stays within
    // one filesystem and is therefore atomic), which means a leak would be
    // visible right where the user works.
    TempDir dir;
    const auto path = dir.path() / "a.txt";

    REQUIRE(common::write_file(path, "content").ok);

    CHECK(CountEntries(dir.path()) == 1);
}

TEST_CASE("a missing parent directory is refused, not created", "[atomic_write]") {
    // Implicit mkdir -p would turn a typo'd model-supplied path into a new tree.
    TempDir dir;
    const auto path = dir.path() / "nope" / "deep" / "a.txt";

    const auto outcome = common::write_file(path, "content");

    CHECK_FALSE(outcome.ok);
    CHECK(outcome.error.find("parent directory") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(dir.path() / "nope"));
}

TEST_CASE("a failed write leaves the original untouched and no debris",
          "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "subdir";
    std::filesystem::create_directory(path);

    const auto outcome = common::write_file(path, "content");

    CHECK_FALSE(outcome.ok);
    CHECK(std::filesystem::is_directory(path));  // unchanged
    CHECK(CountEntries(dir.path()) == 1);         // no stray temp file
}

TEST_CASE("writes empty content", "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "empty.txt";

    const auto outcome = common::write_file(path, "");

    REQUIRE(outcome.ok);
    CHECK(outcome.bytes_written == 0);
    CHECK(std::filesystem::exists(path));
}

TEST_CASE("writes content containing NUL bytes verbatim", "[atomic_write]") {
    // read_window refuses to *read* binary, but writing is a separate decision:
    // a tool that was told to write these bytes should write exactly them.
    TempDir dir;
    const auto path = dir.path() / "bin.dat";
    const std::string content("a\0b", 3);

    const auto outcome = common::write_file(path, content);

    REQUIRE(outcome.ok);
    CHECK(outcome.bytes_written == 3);
    CHECK(ReadBack(path) == content);
}

TEST_CASE("editing an existing file preserves its mode", "[atomic_write][invariant]") {
    // The rename installs a NEW inode, so the target's permissions survive only
    // if the temp file carries them. The previous unconditional 0644 silently
    // stripped executable bits and widened 0600 private files on their next
    // edit -- a file the user could no longer run, now readable by the group.
    TempDir dir;
    const auto path = dir.path() / "script.sh";
    { std::ofstream(path) << "#!/bin/sh\necho hi\n"; }
    REQUIRE(::chmod(path.c_str(), 0700) == 0);

    REQUIRE(common::write_file(path, "#!/bin/sh\necho bye\n").ok);

    struct stat st {};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0700);
}

TEST_CASE("a new file lands with an ordinary create's mode, not mkstemp's 0600",
          "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "new.txt";

    REQUIRE(common::write_file(path, "content").ok);

    // What open(O_CREAT, 0666) gives under this process's umask: 0644 only
    // where the umask is 022, so the expectation is measured, not assumed.
    const auto reference = dir.path() / "reference.txt";
    const int fd = ::open(reference.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
    REQUIRE(fd >= 0);
    ::close(fd);
    struct stat expected {};
    REQUIRE(::stat(reference.c_str(), &expected) == 0);

    struct stat st {};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == (expected.st_mode & 07777));
}

TEST_CASE("a target filename near NAME_MAX still writes", "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / (std::string(250, 'n') + std::string(".txt"));  // 254 bytes: valid

    const auto outcome = common::write_file(path, "content");
    CHECK(outcome.ok);
    CHECK(std::filesystem::exists(path));
}

TEST_CASE("create_perms overrides the default mode for a new file", "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "secret.txt";

    REQUIRE(common::write_file(path, "content",
                              std::filesystem::perms::owner_read |
                                  std::filesystem::perms::owner_write)
                .ok);

    struct stat st {};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CAPTURE(std::oct, st.st_mode & 07777);
    CHECK((st.st_mode & 07777) == 0600);
}

TEST_CASE("an owner-only write narrows an existing file and never follows a symlink",
          "[atomic_write]") {
    TempDir dir;
    const auto path = dir.path() / "private.json";
    std::ofstream(path) << "old";
    REQUIRE(::chmod(path.c_str(), 0644) == 0);

    REQUIRE(common::write_owner_only_file(path, "new").ok);
    struct stat st {};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CAPTURE(std::oct, st.st_mode & 07777);
    CHECK((st.st_mode & 07777) == 0600);  // not the found file's 0644

    // A symlink at the path is replaced by the file, its target untouched.
    const auto target = dir.path() / "elsewhere.txt";
    std::ofstream(target) << "theirs";
    REQUIRE(::chmod(target.c_str(), 0644) == 0);
    const auto link = dir.path() / "linked.json";
    std::filesystem::create_symlink(target, link);
    const auto replaced = common::write_owner_only_file(link, "ours");
    REQUIRE(replaced.ok);
    CHECK_FALSE(replaced.created);  // something was at the path: the link
    CHECK_FALSE(std::filesystem::is_symlink(link));
    REQUIRE(::stat(link.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0600);
    {
        std::ifstream mine(link);
        std::string text;
        mine >> text;
        CHECK(text == "ours");
    }
    REQUIRE(::stat(target.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0644);
    std::ifstream in(target);
    std::string text;
    in >> text;
    CHECK(text == "theirs");
}

TEST_CASE("an owner-only write creates a fresh file 0600 and replaces any link at the path",
          "[atomic_write]") {
    TempDir dir;
    struct stat st {};
    const auto fresh = dir.path() / "fresh.json";
    const auto made = common::write_owner_only_file(fresh, "new");
    REQUIRE(made.ok);
    CHECK(made.created);
    REQUIRE(::stat(fresh.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0600);

    // A dangling link is something at the path: replaced, not "created".
    const auto dangling = dir.path() / "dangling.json";
    std::filesystem::create_symlink(dir.path() / "nowhere", dangling);
    const auto over_dangling = common::write_owner_only_file(dangling, "x");
    REQUIRE(over_dangling.ok);
    CHECK_FALSE(over_dangling.created);
    CHECK_FALSE(std::filesystem::is_symlink(dangling));
    CHECK_FALSE(std::filesystem::exists(dir.path() / "nowhere"));

    // A link to a directory is replaced too -- never followed into it.
    const auto subdir = dir.path() / "sub";
    std::filesystem::create_directory(subdir);
    const auto to_dir = dir.path() / "to_dir.json";
    std::filesystem::create_symlink(subdir, to_dir);
    const auto over_dir_link = common::write_owner_only_file(to_dir, "y");
    REQUIRE(over_dir_link.ok);
    CHECK_FALSE(over_dir_link.created);
    CHECK(std::filesystem::is_regular_file(std::filesystem::symlink_status(to_dir)));
    REQUIRE(::lstat(to_dir.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0600);
    {
        std::ifstream in(to_dir);
        std::string text;
        in >> text;
        CHECK(text == "y");
    }
    CHECK(std::filesystem::is_empty(subdir));
    // The directory itself is still refused.
    CHECK_FALSE(common::write_owner_only_file(subdir, "z").ok);
}

TEST_CASE("a path whose state cannot be read is refused, not taken as absent",
          "[atomic_write][regression]") {
    // Review: a symlink_status failure other than "nothing there" (a name
    // past NAME_MAX here) read as no file, so the write went ahead -- into a
    // temp file and a rename bound to fail -- calling it created.
    TempDir dir;
    const auto too_long = common::write_owner_only_file(dir.path() / std::string(300, 'n'), "x");
    CHECK_FALSE(too_long.ok);
    CHECK(too_long.error.find("cannot inspect") != std::string::npos);
}

TEST_CASE("a plain write over a dangling link writes a fresh file's mode", "[atomic_write]") {
    TempDir dir;
    const auto dangling = dir.path() / "dangling.txt";
    std::filesystem::create_symlink(dir.path() / "nowhere", dangling);
    const auto outcome = common::write_file(dangling, "x", std::filesystem::perms::owner_read |
                                                               std::filesystem::perms::owner_write);
    REQUIRE(outcome.ok);
    CHECK_FALSE(outcome.created);
    struct stat st {};
    REQUIRE(::stat(dangling.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0600);
}

TEST_CASE("a plain write over a symlink gets a new file's mode, not the link target's",
          "[atomic_write][regression]") {
    // The default mode followed the link: the replacement inode took the
    // target's 0777, a mode no new file gets.
    TempDir dir;
    const auto target = dir.path() / "shared.sh";
    std::ofstream(target) << "theirs";
    REQUIRE(::chmod(target.c_str(), 0777) == 0);
    const auto link = dir.path() / "mine.sh";
    std::filesystem::create_symlink(target, link);

    const auto outcome = common::write_file(link, "ours");
    REQUIRE(outcome.ok);
    CHECK_FALSE(outcome.created);
    CHECK_FALSE(std::filesystem::is_symlink(link));
    struct stat st {};
    REQUIRE(::stat(link.c_str(), &st) == 0);
    CAPTURE(std::oct, st.st_mode & 07777);
    // A new file is 0666 less the umask: never executable, whatever the umask.
    CHECK((st.st_mode & 0111) == 0);
    REQUIRE(::stat(target.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0777);  // the target is not this write's

    // Never wider than the target either: a link to a private file stays
    // private through the replacement.
    const auto secret = dir.path() / "secret.json";
    std::ofstream(secret) << "{}";
    REQUIRE(::chmod(secret.c_str(), 0600) == 0);
    const auto secret_link = dir.path() / "settings.json";
    std::filesystem::create_symlink(secret, secret_link);
    REQUIRE(common::write_file(secret_link, "{\"a\":1}").ok);
    REQUIRE(::lstat(secret_link.c_str(), &st) == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK((st.st_mode & 077) == 0);
}

TEST_CASE("a caller-given mode over a symlink is the new file's, not the link target's",
          "[atomic_write][regression]") {
    // The rename replaces the link with a new inode; keeping the target's
    // 0644 for it published an owner-only write to every local user.
    TempDir dir;
    const auto target = dir.path() / "shared.json";
    std::ofstream(target) << "theirs";
    REQUIRE(::chmod(target.c_str(), 0644) == 0);
    const auto link = dir.path() / "secret.json";
    std::filesystem::create_symlink(target, link);

    const auto outcome = common::write_file(link, "ours", std::filesystem::perms::owner_read |
                                                              std::filesystem::perms::owner_write);
    REQUIRE(outcome.ok);
    CHECK_FALSE(std::filesystem::is_symlink(link));
    struct stat st {};
    REQUIRE(::stat(link.c_str(), &st) == 0);
    CAPTURE(std::oct, st.st_mode & 07777);
    CHECK((st.st_mode & 07777) == 0600);
    REQUIRE(::stat(target.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0644);  // the target is not this write's
}
