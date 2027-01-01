#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <fstream>
#include <string>

#include <unistd.h>

#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/path_confinement.hpp"
#include "minimal/tools/policy.hpp"

using namespace minimal::tools;

namespace {

// One enclosing arena so tests never touch anything in the OS temp dir besides
// this single directory; project/ and outside_sibling/ are siblings inside it,
// which is what lets ".." traversal reach "outside" without leaving the arena.
// The arena is unique per process: catch_discover_tests runs every TEST_CASE as
// its own ctest entry, so a fixed path would be wiped out from under a
// concurrent run of this very file (ctest -j).
struct TempProject {
    minimal::testing::TempDir tempdir;
    std::filesystem::path arena = tempdir.path();
    std::filesystem::path root = arena / "project";
    std::filesystem::path outside = arena / "outside_sibling";

    TempProject() {
        std::filesystem::create_directories(root / "subdir");
        std::filesystem::create_directories(outside);
        { std::ofstream(root / "inside.txt") << "hi"; }
        { std::ofstream(outside / "secret.txt") << "shh"; }
    }
};

}  // namespace

TEST_CASE("confine resolves a path inside the root", "[path_confinement]") {
    TempProject project;
    auto result = confine(project.root, "inside.txt", /*must_exist=*/true);
    CHECK(result.ok);
    CHECK_FALSE(result.outside_project_root);
    CHECK(result.absolute_path == std::filesystem::canonical(project.root / "inside.txt"));
}

TEST_CASE("confine reports .. traversal as outside, not unsafe", "[path_confinement]") {
    TempProject project;
    auto result = confine(project.root, "../outside_sibling/secret.txt", /*must_exist=*/true);
    CHECK(result.ok);
    CHECK(result.outside_project_root);
}

TEST_CASE("confine reports an absolute escape as outside", "[path_confinement]") {
    TempProject project;
    auto result = confine(project.root, "/etc/hosts", /*must_exist=*/true);
    CHECK(result.ok);
    CHECK(result.outside_project_root);
}

TEST_CASE("confine follows a symlink that escapes the root", "[path_confinement]") {
    TempProject project;
    std::error_code ec;
    std::filesystem::create_symlink(project.outside, project.root / "escape_link", ec);
    REQUIRE_FALSE(ec);

    auto result = confine(project.root, "escape_link/secret.txt", /*must_exist=*/true);
    CHECK(result.ok);
    CHECK(result.outside_project_root);
}

TEST_CASE("confine follows a dangling symlink to where a create would land",
          "[path_confinement][regression]") {
    // weakly_canonical stops at a link whose target is missing, so the link's
    // own (inside) path was returned while `echo x > link` creates the target
    // outside the project.
    TempProject project;
    std::error_code ec;
    std::filesystem::create_symlink(project.outside / "new.txt", project.root / "dangling", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_symlink("../../outside_sibling/gone", project.root / "subdir" / "rel",
                                    ec);
    REQUIRE_FALSE(ec);

    auto result = confine(project.root, "dangling", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK(result.outside_project_root);
    CHECK(result.absolute_path ==
          std::filesystem::canonical(project.outside) / "new.txt");
    // A relative target, and a dangling link in the middle of the path.
    result = confine(project.root, "subdir/rel/deeper/x.txt", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK(result.outside_project_root);
    CHECK(result.absolute_path ==
          std::filesystem::canonical(project.outside) / "gone" / "deeper" / "x.txt");
    // A dangling link to inside the project stays inside.
    std::filesystem::create_symlink(project.root / "later.txt", project.root / "to_inside", ec);
    REQUIRE_FALSE(ec);
    result = confine(project.root, "to_inside", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK_FALSE(result.outside_project_root);
    // A missing file under no link is the path as written.
    result = confine(project.root, "subdir/new.txt", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK_FALSE(result.outside_project_root);
    CHECK(result.relative_to_root == std::filesystem::path("subdir") / "new.txt");
}

TEST_CASE("confine follows a chain of dangling links, within the hop bound",
          "[path_confinement][regression]") {
    TempProject project;
    std::error_code ec;
    // hop_a -> hop_b -> outside/new.txt: both dangle; the create lands outside.
    std::filesystem::create_symlink(project.outside / "new.txt", project.root / "hop_b", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_symlink("hop_b", project.root / "hop_a", ec);
    REQUIRE_FALSE(ec);
    auto result = confine(project.root, "hop_a", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK(result.outside_project_root);

    // A chain longer than kMaxDanglingSymlinkHops is refused, not followed --
    // by the OS's own link limit where it is lower (macOS 32, Linux 40), the
    // hop bound being the backstop where it is not.
    const int links = kMaxDanglingSymlinkHops + 5;
    std::filesystem::create_symlink(project.root / "inside_gone",
                                    project.root / ("chain_" + std::to_string(links)), ec);
    REQUIRE_FALSE(ec);
    for (int i = links - 1; i >= 0; --i) {
        std::filesystem::create_symlink("chain_" + std::to_string(i + 1),
                                        project.root / ("chain_" + std::to_string(i)), ec);
        REQUIRE_FALSE(ec);
    }
    result = confine(project.root, "chain_0", /*must_exist=*/false);
    CHECK_FALSE(result.ok);
}

TEST_CASE("confine fails closed on a dangling symlink loop", "[path_confinement]") {
    TempProject project;
    std::error_code ec;
    std::filesystem::create_symlink(project.root / "loop_d", project.root / "loop_c", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_symlink(project.root / "loop_c", project.root / "loop_d", ec);
    REQUIRE_FALSE(ec);
    auto result = confine(project.root, "loop_c/x", /*must_exist=*/false);
    CHECK_FALSE(result.ok);
}

TEST_CASE("confine fails closed on a symlink loop", "[path_confinement]") {
    TempProject project;
    std::error_code ec;
    std::filesystem::create_symlink(project.root / "loop_a", project.root / "loop_b", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_symlink(project.root / "loop_b", project.root / "loop_a", ec);
    REQUIRE_FALSE(ec);

    auto result = confine(project.root, "loop_a", /*must_exist=*/true);
    CHECK_FALSE(result.ok);
    CHECK_FALSE(result.error.empty());
}

TEST_CASE("confine rejects embedded NUL outright", "[path_confinement]") {
    TempProject project;
    const std::string with_nul = std::string("inside") + '\0' + ".txt";
    auto result = confine(project.root, with_nul, /*must_exist=*/false);
    CHECK_FALSE(result.ok);
}

TEST_CASE("confine treats literal encoded-traversal text as an inert filename", "[path_confinement]") {
    // std::filesystem never URL-decodes, so "%2e%2e" is just a filename, not a
    // traversal attempt -- the encoded-traversal attack class is defeated by real
    // filesystem canonicalization, not by string blacklisting.
    TempProject project;
    auto result = confine(project.root, "%2e%2e/secret.txt", /*must_exist=*/false);
    CHECK(result.ok);
    CHECK_FALSE(result.outside_project_root);
}

TEST_CASE("confine carries the project-relative form of the resolved path", "[path_confinement]") {
    TempProject project;
    std::filesystem::create_directories(project.root / "sub");

    const auto in_root = confine(project.root, "sub/deep.txt", /*must_exist=*/false);
    CHECK(in_root.ok);
    CHECK(in_root.relative_to_root == std::filesystem::path("sub/deep.txt"));

    // Root-level file: no leading "./".
    const auto top = confine(project.root, "inside.txt", /*must_exist=*/false);
    CHECK(top.ok);
    CHECK(top.relative_to_root == std::filesystem::path("inside.txt"));

    // Outside the root: the only form lexically_relative can produce is
    // ".."-prefixed -- non-empty, and consumers gate on outside_project_root,
    // not on emptiness.
    const auto outside = confine(project.root, "../outside_sibling/secret.txt", /*must_exist=*/false);
    CHECK(outside.ok);
    CHECK(outside.outside_project_root);
    REQUIRE_FALSE(outside.relative_to_root.empty());
    CHECK(outside.relative_to_root.begin()->string() == "..");
}

TEST_CASE("ProjectRelativePrefix: dir, file parent, root, and outside-root shapes",
          "[path_confinement]") {
    TempProject project;
    std::filesystem::create_directories(project.root / "sub");
    std::ofstream(project.root / "sub" / "solo.txt").put('x');

    const auto dir = confine(project.root, "sub", /*must_exist=*/true);
    CHECK(dir.ok);
    CHECK(ProjectRelativePrefix(dir, /*is_dir=*/true) == "sub/");

    const auto file = confine(project.root, "sub/solo.txt", /*must_exist=*/true);
    CHECK(file.ok);
    // A file root is reported by the walker under its bare filename, so the
    // prefix must be the PARENT's -- never "sub/solo.txt/".
    CHECK(ProjectRelativePrefix(file, /*is_dir=*/false) == "sub/");

    const auto root = confine(project.root, ".", /*must_exist=*/true);
    CHECK(root.ok);
    CHECK_FALSE(root.outside_project_root);
    CHECK(ProjectRelativePrefix(root, /*is_dir=*/true) == "");
    CHECK(ProjectRelativePrefix(root, /*is_dir=*/false) == "");

    const auto file_at_top = confine(project.root, "top.txt", /*must_exist=*/false);
    CHECK(file_at_top.ok);
    CHECK(ProjectRelativePrefix(file_at_top, /*is_dir=*/false) == "");

    const auto outside = confine(project.root, "../outside.txt", /*must_exist=*/false);
    CHECK(outside.ok);
    CHECK(outside.outside_project_root);
    CHECK(ProjectRelativePrefix(outside, /*is_dir=*/true) == "");

    const auto failed = confine(project.root, "no/such/thing", /*must_exist=*/true);
    CHECK_FALSE(failed.ok);
    CHECK(ProjectRelativePrefix(failed, /*is_dir=*/true) == "");
}
