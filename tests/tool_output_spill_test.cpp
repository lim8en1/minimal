#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/policy.hpp"
#include "minimal/tools/tool_output_spill.hpp"

using namespace minimal;
using minimal::testing::TempDir;

namespace {

std::string Slurp(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("HeadTail keeps the start and the end within the cap", "[tool_output_spill]") {
    std::string text;
    for (int i = 0; i < 1000; ++i) text += "line-" + std::to_string(i) + "\n";

    CHECK(tools::HeadTail("short", 100) == "short");

    const auto cut = tools::HeadTail(text, 400);
    CHECK(cut.rfind("line-0\n", 0) == 0);
    CHECK(cut.find("line-999\n") != std::string::npos);
    CHECK(cut.find("bytes omitted") != std::string::npos);
    CHECK(cut.size() < 400 + 48);
}

TEST_CASE("HeadTail never splits a UTF-8 character at either cut", "[tool_output_spill]") {
    const std::string euro = "\xE2\x82\xAC";  // 3 bytes
    std::string text;
    for (int i = 0; i < 200; ++i) text += euro;  // 600 bytes, no ASCII to land on

    const auto cut = tools::HeadTail(text, 100);
    const auto marker = cut.find("\n[...");
    REQUIRE(marker != std::string::npos);
    CHECK(marker % 3 == 0);  // the head is whole characters
    const auto tail_start = cut.find("...]\n") + 5;
    CHECK((cut.size() - tail_start) % 3 == 0);  // so is the tail
}

TEST_CASE("CapWithSpill saves the whole text and names it; within the cap nothing is written",
          "[tool_output_spill]") {
    TempDir dir;
    const std::string big(10000, 'x');

    tools::ToolOutputSpill none(dir.path(), "s1", "small.txt");
    CHECK(tools::CapWithSpill("tiny", 100, none) == "tiny");
    CHECK_FALSE(std::filesystem::exists(dir.path() / ".minimal"));

    tools::ToolOutputSpill spill(dir.path(), "s1", "call-1.txt");
    const auto text = tools::CapWithSpill(big, 1000, spill);
    CHECK(text.find("[Output cut to 1000 of 10000 bytes") != std::string::npos);
    CHECK(text.find(".minimal/tool-output/s1/call-1.txt") != std::string::npos);
    CHECK(Slurp(dir.path() / ".minimal/tool-output/s1/call-1.txt") == big);
    // Scoped to tool-output/ alone: other .minimal/ content stays tracked.
    CHECK(Slurp(dir.path() / ".minimal/tool-output/.gitignore") == "*\n");
    CHECK_FALSE(std::filesystem::exists(dir.path() / ".minimal/.gitignore"));
}

TEST_CASE("a spill that cannot be written says so instead of naming a missing file",
          "[tool_output_spill]") {
    tools::ToolOutputSpill spill(std::filesystem::path(), "s1", "x.txt");
    const auto text = tools::CapWithSpill(std::string(5000, 'y'), 1000, spill);
    CHECK_FALSE(spill.ok());
    CHECK(text.find("Saving the full output failed") != std::string::npos);
    CHECK(text.find(".minimal/tool-output") == std::string::npos);
}

TEST_CASE("a spill with no project root prunes nothing under the cwd", "[tool_output_spill]") {
    // With an empty root the session dir is a RELATIVE path, and the failed
    // spill's Finish still pruned it -- under whatever the server's cwd was.
    TempDir dir;
    const auto cwd_session_dir = dir.path() / tools::ToolOutputDir(std::filesystem::path(), "s1");
    std::filesystem::create_directories(cwd_session_dir);
    const std::size_t files = tools::kSpillKeepPerSession + 3;
    for (std::size_t i = 0; i < files; ++i) {
        std::string name = "f";
        name += std::to_string(i);
        name += ".txt";
        std::ofstream(cwd_session_dir / name) << "x";
    }
    {
        struct RestoreCwd {
            std::filesystem::path previous = std::filesystem::current_path();
            ~RestoreCwd() { std::filesystem::current_path(previous); }
        } restore;
        std::filesystem::current_path(dir.path());
        tools::ToolOutputSpill spill(std::filesystem::path(), "s1", "x.txt");
        (void)tools::CapWithSpill(std::string(5000, 'y'), 1000, spill);
        CHECK_FALSE(spill.ok());
    }
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(cwd_session_dir)) {
        ++count;
    }
    CHECK(count == files);
}

TEST_CASE("a backend-issued name cannot walk out of the session dir", "[tool_output_spill]") {
    TempDir dir;
    tools::ToolOutputSpill spill(dir.path(), "../s1", "../../escape.txt");
    spill.Append("data");
    spill.Finish();
    REQUIRE(spill.ok());
    CHECK(spill.RelativePath().find("..") == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(dir.path().parent_path() / "escape.txt"));
}

TEST_CASE("a session dir keeps only the newest spills", "[tool_output_spill]") {
    TempDir dir;
    const auto session_dir = tools::ToolOutputDir(dir.path(), "s1");
    for (std::size_t i = 0; i < tools::kSpillKeepPerSession + 5; ++i) {
        tools::ToolOutputSpill spill(dir.path(), "s1", "f" + std::to_string(i) + ".txt");
        spill.Append("x");
        spill.Finish();
        // Distinct, increasing mtimes in the past regardless of filesystem
        // resolution, so each fresh write is the newest when it prunes.
        std::filesystem::last_write_time(
            session_dir / ("f" + std::to_string(i) + ".txt"),
            std::filesystem::file_time_type::clock::now() - std::chrono::seconds(1000 - i));
    }
    // One more write prunes against the mtimes set above.
    tools::ToolOutputSpill last(dir.path(), "s1", "last.txt");
    last.Append("x");
    last.Finish();

    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(session_dir)) ++count;
    CHECK(count == tools::kSpillKeepPerSession);
    CHECK_FALSE(std::filesystem::exists(session_dir / "f0.txt"));  // oldest went first
    CHECK(std::filesystem::exists(session_dir / ("f" + std::to_string(tools::kSpillKeepPerSession + 4) + ".txt")));
}

TEST_CASE("finishing a spill never prunes the file just finished", "[tool_output_spill]") {
    // A background task's spill can be the session dir's oldest file by the
    // time the task ends; its own prune deleted it, and the result named a
    // file that was gone.
    TempDir dir;
    const auto session_dir = tools::ToolOutputDir(dir.path(), "s1");
    tools::ToolOutputSpill old_task(dir.path(), "s1", "old-task.txt");
    old_task.Append("x");
    for (std::size_t i = 0; i < tools::kSpillKeepPerSession + 5; ++i) {
        tools::ToolOutputSpill spill(dir.path(), "s1", "f" + std::to_string(i) + ".txt");
        spill.Append("x");
        spill.Finish();
        // All newer than the still-open spill, whatever the clock resolution.
        std::filesystem::last_write_time(
            session_dir / ("f" + std::to_string(i) + ".txt"),
            std::filesystem::file_time_type::clock::now() + std::chrono::hours(1));
    }
    old_task.Finish();

    CHECK(std::filesystem::exists(session_dir / "old-task.txt"));
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(session_dir)) ++count;
    CHECK(count == tools::kSpillKeepPerSession);
}

TEST_CASE("a spill never follows a symlink planted on its path", "[tool_output_spill]") {
    // The project is model-writable and may be a checkout: a link at the file
    // or at one of its dirs must not route the truncating write outside it.
    TempDir project;
    TempDir outside;
    const auto victim = outside.path() / "victim.txt";
    std::ofstream(victim) << "keep";

    SECTION("at the file") {
        const auto session_dir = tools::ToolOutputDir(project.path(), "s1");
        std::filesystem::create_directories(session_dir);
        std::filesystem::create_symlink(victim, session_dir / "call-1.txt");
        tools::ToolOutputSpill spill(project.path(), "s1", "call-1.txt");
        const auto text = tools::CapWithSpill(std::string(5000, 'y'), 1000, spill);
        CHECK_FALSE(spill.ok());
        CHECK(text.find("Saving the full output failed") != std::string::npos);
    }
    SECTION("at a dir") {
        std::filesystem::create_directory_symlink(outside.path(), project.path() / ".minimal");
        tools::ToolOutputSpill spill(project.path(), "s1", "victim.txt");
        const auto text = tools::CapWithSpill(std::string(5000, 'y'), 1000, spill);
        CHECK_FALSE(spill.ok());
        CHECK(text.find("is a symlink") != std::string::npos);
        CHECK_FALSE(std::filesystem::exists(outside.path() / "tool-output"));
    }
    SECTION("at the session dir, whose files the prune must not touch") {
        const auto session_dir = tools::ToolOutputDir(project.path(), "s1");
        std::filesystem::create_directories(session_dir.parent_path());
        for (std::size_t i = 0; i < tools::kSpillKeepPerSession + 5; ++i) {
            std::ofstream(outside.path() / ("f" + std::to_string(i) + ".txt")) << "x";
        }
        std::filesystem::create_directory_symlink(outside.path(), session_dir);
        tools::ToolOutputSpill spill(project.path(), "s1", "call-1.txt");
        (void)tools::CapWithSpill(std::string(5000, 'y'), 1000, spill);
        spill.Finish();
        CHECK_FALSE(spill.ok());
        for (std::size_t i = 0; i < tools::kSpillKeepPerSession + 5; ++i) {
            CHECK(std::filesystem::exists(outside.path() / ("f" + std::to_string(i) + ".txt")));
        }
    }
    CHECK(Slurp(victim) == "keep");
}

TEST_CASE("a spill stops at its byte ceiling and says so", "[tool_output_spill]") {
    // A chatty background command streams into its spill for as long as it
    // runs: the file is bounded, and the note says it holds only the start.
    TempDir dir;
    tools::ToolOutputSpill spill(dir.path(), "s1", "chatty.txt");
    const std::string chunk(common::kMiB, 'z');
    const std::size_t chunks = tools::kSpillMaxBytes / common::kMiB + 2;
    for (std::size_t i = 0; i < chunks; ++i) REQUIRE(spill.Append(chunk));
    spill.Finish();
    REQUIRE(spill.ok());
    CHECK(spill.truncated());

    const auto path = tools::ToolOutputDir(dir.path(), "s1") / "chatty.txt";
    const std::string saved = Slurp(path);
    REQUIRE(saved.size() > tools::kSpillMaxBytes);
    CHECK(saved.find_first_not_of('z') == tools::kSpillMaxBytes);
    CHECK(saved.find("the rest of the output was not saved", tools::kSpillMaxBytes) !=
          std::string::npos);
    CHECK(saved.size() < tools::kSpillMaxBytes + 200);
    const std::string note = spill.Note(1000, chunks * chunk.size());
    std::string saved_words = "first ";
    saved_words += std::to_string(tools::kSpillMaxBytes);
    saved_words += " bytes are saved at";
    CHECK(note.find(saved_words) != std::string::npos);

    // Adopted later (a resend names it): still the cut file, not the whole.
    tools::ToolOutputSpill adopted(dir.path(), "s1", "chatty.txt");
    REQUIRE(adopted.AdoptExisting());
    CHECK(adopted.truncated());
}

TEST_CASE("a spill's ceiling never tears a character the last chunk began",
          "[tool_output_spill][regression]") {
    // The cut saw only the new chunk: its leading continuation bytes were
    // dropped, and the file ended mid-character before the note.
    TempDir dir;
    tools::ToolOutputSpill spill(dir.path(), "s1", "euro.txt");
    std::string head(tools::kSpillMaxBytes - 1, 'a');
    head += '\xE2';  // U+20AC's lead, exactly at the ceiling
    REQUIRE(spill.Append(head));
    REQUIRE(spill.Append("\x82\xAC and more"));
    spill.Finish();
    REQUIRE(spill.ok());
    const std::string saved = Slurp(tools::ToolOutputDir(dir.path(), "s1") / "euro.txt");
    REQUIRE(saved.size() > tools::kSpillMaxBytes + 2);
    CHECK(saved.substr(tools::kSpillMaxBytes - 1, 4) == "\xE2\x82\xAC\n");

    // One byte of room, a 4-byte character half written: finished too.
    tools::ToolOutputSpill emoji(dir.path(), "s1", "emoji.txt");
    std::string start(tools::kSpillMaxBytes - 3, 'a');
    start += "\xF0\x9F";  // U+1F600's first two bytes
    REQUIRE(emoji.Append(start));
    REQUIRE(emoji.Append("\x98\x80 and more"));
    emoji.Finish();
    const std::string kept = Slurp(tools::ToolOutputDir(dir.path(), "s1") / "emoji.txt");
    CHECK(kept.substr(tools::kSpillMaxBytes - 3, 5) == "\xF0\x9F\x98\x80\n");

    // The rest never arrives whole before the ceiling's cut: the begun bytes
    // come off instead, and the file ends on a whole character.
    tools::ToolOutputSpill split(dir.path(), "s1", "split.txt");
    std::string lead(tools::kSpillMaxBytes - 1, 'a');
    lead += '\xF0';
    REQUIRE(split.Append(lead));
    REQUIRE(split.Append("\x9F\x98"));  // past the ceiling, still not whole
    REQUIRE(split.Append("\x80 rest"));
    split.Finish();
    REQUIRE(split.ok());
    const std::string cut = Slurp(tools::ToolOutputDir(dir.path(), "s1") / "split.txt");
    CHECK(cut.substr(tools::kSpillMaxBytes - 2, 2) == "a\n");
}
