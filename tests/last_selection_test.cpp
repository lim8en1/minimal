#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "minimal/client/last_selection.hpp"
#include "minimal/testing/temp_dir.hpp"

using minimal::client::LastSelectionStore;

TEST_CASE("last selection: per project, with a global fallback", "[last_selection]") {
    minimal::testing::TempDir dir;
    const LastSelectionStore store(dir.path() / "last_selection.json");

    CHECK(store.For("/repo/a").agent.empty());   // no file yet: nothing remembered

    store.Record("/repo/a", std::string("plan"), std::string("local/qwen4"));
    CHECK(store.For("/repo/a").agent == "plan");
    CHECK(store.For("/repo/a").model == "local/qwen4");
    // Another project with no entry of its own gets the global last pick.
    CHECK(store.For("/repo/b").agent == "plan");

    store.Record("/repo/b", std::string("build"), std::nullopt);
    CHECK(store.For("/repo/b").agent == "build");
    CHECK(store.For("/repo/b").model == "local/qwen4");  // the global model, untouched
    CHECK(store.For("/repo/a").agent == "plan");         // a's own entry wins over global
}

TEST_CASE("last selection: an empty model is back to the default", "[last_selection]") {
    minimal::testing::TempDir dir;
    const LastSelectionStore store(dir.path() / "last_selection.json");
    store.Record("/repo", std::string("plan"), std::string("local/qwen4"));
    store.Record("/repo", std::nullopt, std::string());
    CHECK(store.For("/repo").model.empty());
    CHECK(store.For("/repo").agent == "plan");
}

TEST_CASE("last selection: Forget drops what the server refused", "[last_selection]") {
    minimal::testing::TempDir dir;
    const LastSelectionStore store(dir.path() / "last_selection.json");
    store.Record("/repo", std::string("gone"), std::string("old/model"));
    store.Forget("/repo", /*agent=*/false, /*model=*/true);
    CHECK(store.For("/repo").agent == "gone");
    CHECK(store.For("/repo").model.empty());
    CHECK(store.For("/elsewhere").model.empty());   // the global copy too
}

TEST_CASE("last selection: Forget with nothing to forget leaves the file as it was",
          "[last_selection]") {
    // operator[] inserted null "projects"/"global" members and the file was
    // rewritten for nothing.
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "last_selection.json";
    std::ofstream(path) << R"({"other": 1})";
    const LastSelectionStore store(path);
    store.Forget("/repo", /*agent=*/true, /*model=*/true);
    std::ifstream in(path);
    CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == R"({"other": 1})");
}

TEST_CASE("last selection: a project field of the wrong type falls back to the global pick",
          "[last_selection]") {
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "last_selection.json";
    std::ofstream(path) << R"({"global": {"model": "local/a"}, "projects": {"/repo": {"model": 5}}})";
    const LastSelectionStore store(path);
    CHECK(store.For("/repo").model == "local/a");
}

TEST_CASE("last selection: a broken file reads as empty and is replaced", "[last_selection]") {
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "last_selection.json";
    std::ofstream(path) << "{ not json";
    const LastSelectionStore store(path);
    CHECK(store.For("/repo").agent.empty());
    store.Record("/repo", std::string("plan"), std::nullopt);
    CHECK(store.For("/repo").agent == "plan");
}

TEST_CASE("last selection: a file that cannot be read is never rewritten",
          "[last_selection]") {
    // ReadDoc treated an unreadable file as empty, so the next Record wrote a
    // document holding only the new pick: every other project's was gone.
    // root bypasses POSIX read permissions, which would make this pass
    // whatever the code does.
    if (::geteuid() == 0) {
        WARN("skipped: running as root, which bypasses POSIX read permissions");
        return;
    }
    minimal::testing::TempDir dir;
    const auto file = dir.path() / "last_selection.json";
    const LastSelectionStore store(file);
    store.Record("/repo/a", std::string("plan"), std::string("local/qwen4"));
    std::string before;
    {
        std::ifstream in(file);
        before.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    std::filesystem::permissions(file, std::filesystem::perms::none);
    store.Record("/repo/b", std::string("build"), std::nullopt);
    store.Forget("/repo/a", /*agent=*/true, /*model=*/true);
    std::filesystem::permissions(
        file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);

    std::ifstream in(file);
    const std::string after{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    CHECK(after == before);
}

TEST_CASE("last selection: concurrent updates are not lost", "[last_selection]") {
    // Record runs on the UI thread and Forget on the RPC worker; each rewrites
    // the whole file, and unordered they dropped each other's change.
    minimal::testing::TempDir dir;
    const LastSelectionStore store(dir.path() / "last_selection.json");
    constexpr int kThreads = 8;
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&store, i] {
            store.Record("/repo/" + std::to_string(i), std::string("agent"), std::nullopt);
        });
    }
    for (auto& thread : threads) thread.join();
    for (int i = 0; i < kThreads; ++i) {
        CHECK(store.For("/repo/" + std::to_string(i)).agent == "agent");
    }
}
