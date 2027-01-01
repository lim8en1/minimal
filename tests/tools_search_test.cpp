// tools-search: glob matcher, gitignore rules, tree walker, and the two
// tools. Pure logic (tier 1) plus real-filesystem traversal against a temp
// project_root (tier 3) -- traversal is exactly the layer a fake would paper
// over, so nothing here fakes the filesystem.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#include <re2/re2.h>

#include "glob_matcher.hpp"
#include "grep_tool.hpp"
#include "ignore_rules.hpp"
#include "search_settings.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "glob_tool.hpp"
#include "tree_walker.hpp"
#include "fakes.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "tools-search/permission.hpp"
#include "tools-search/policy.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"

using namespace minimal;
using minimal::testing::TempDir;
using tools_search::GlobFlags;

namespace {

bool Matches(const std::string& regex_source, const std::string& subject) {
    const re2::RE2 re(regex_source);
    return re.ok() && re2::RE2::FullMatch(subject, re);
}

struct Fixture {
    TempDir dir;
    tools_search::SearchSettings settings;

    tools::ToolContext Context() {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = dir.path();
        return ctx;
    }

    std::filesystem::path Write(const std::string& name, const std::string& content) {
        const auto path = dir.path() / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out << content;
        return path;
    }

    void WriteIgnore(const std::string& dir_name, const std::string& content) {
        Write(dir_name.empty() ? ".gitignore" : dir_name + "/.gitignore", content);
    }

    std::vector<std::string> Lines(const tools::ToolResult& result) const {
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (start < result.content_text.size()) {
            const auto nl = result.content_text.find('\n', start);
            if (nl == std::string::npos) {
                lines.push_back(result.content_text.substr(start));
                break;
            }
            lines.push_back(result.content_text.substr(start, nl - start));
            start = nl + 1;
        }
        return lines;
    }
};

}  // namespace

// --- glob matcher ------------------------------------------------------------

TEST_CASE("glob and grep rows summarize as pattern, root and filter -- not JSON",
          "[tools_search][tool_summary]") {
    Fixture f;
    auto glob = tools_search::MakeGlobTool(f.settings);
    auto grep = tools_search::MakeGrepTool(f.settings);
    CHECK(glob->Summary({{"pattern", "**/README.md"}}) == "**/README.md");
    CHECK(glob->Summary({{"pattern", "*.cpp"}, {"path", "src"}}) == "*.cpp in src");
    CHECK(grep->Summary({{"pattern", "TODO"}, {"path", "src"}, {"glob", "*.hpp"}}) ==
          "TODO in src (*.hpp)");
    CHECK(grep->Summary({{"path", "src"}}).empty());
}

TEST_CASE("glob translation: single-segment patterns stay within a segment",
          "[tools_search][glob_matcher]") {
    CHECK(Matches(*tools_search::GlobToRegex("*.cpp", GlobFlags::kNone), "main.cpp"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("*.cpp", GlobFlags::kNone), "src/main.cpp"));
    CHECK(Matches(*tools_search::GlobToRegex("a?c", GlobFlags::kNone), "abc"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("a?c", GlobFlags::kNone), "a/c"));
}

TEST_CASE("glob translation: ** spans directories in its three placements",
          "[tools_search][glob_matcher]") {
    // Leading: zero or more directories.
    CHECK(Matches(*tools_search::GlobToRegex("**/b", GlobFlags::kNone), "b"));
    CHECK(Matches(*tools_search::GlobToRegex("**/b", GlobFlags::kNone), "x/b"));
    CHECK(Matches(*tools_search::GlobToRegex("**/b", GlobFlags::kNone), "x/y/b"));
    // Trailing: everything beneath, never the directory itself.
    CHECK(Matches(*tools_search::GlobToRegex("a/**", GlobFlags::kNone), "a/b"));
    CHECK(Matches(*tools_search::GlobToRegex("a/**", GlobFlags::kNone), "a/b/c"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("a/**", GlobFlags::kNone), "a"));
    // Middle: the preceding slash was already emitted literally.
    CHECK(Matches(*tools_search::GlobToRegex("a/**/c", GlobFlags::kNone), "a/c"));
    CHECK(Matches(*tools_search::GlobToRegex("a/**/c", GlobFlags::kNone), "a/b/c"));
    // Regression: a BARE "**" (the whole pattern, no leading/trailing `/` to
    // land it in one of the three placements above) fell through to the
    // "consecutive asterisks collapse to one" rule and matched only a single
    // path segment, not the whole tree the way ripgrep/VS Code treat it.
    CHECK(Matches(*tools_search::GlobToRegex("**", GlobFlags::kNone), "b"));
    CHECK(Matches(*tools_search::GlobToRegex("**", GlobFlags::kNone), "x/b"));
    CHECK(Matches(*tools_search::GlobToRegex("**", GlobFlags::kNone), "x/y/b"));
}

TEST_CASE("glob translation: braces alternate only when asked",
          "[tools_search][glob_matcher]") {
    CHECK(Matches(*tools_search::GlobToRegex("{a,b}.txt", GlobFlags::kBraceAlternation), "a.txt"));
    CHECK(Matches(*tools_search::GlobToRegex("{a,b}.txt", GlobFlags::kBraceAlternation), "b.txt"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("{a,b}.txt", GlobFlags::kBraceAlternation), "c.txt"));
    // gitignore semantics: braces are literal characters.
    CHECK(Matches(*tools_search::GlobToRegex("{a}", GlobFlags::kNone), "{a}"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("{a}", GlobFlags::kBraceAlternation), "{a}"));
}

TEST_CASE("glob translation: unterminated constructs fail the pattern",
          "[tools_search][glob_matcher]") {
    CHECK_FALSE(tools_search::GlobToRegex("a[b", GlobFlags::kNone).has_value());
    CHECK_FALSE(tools_search::GlobToRegex("{a,b", GlobFlags::kBraceAlternation).has_value());
    CHECK_FALSE(tools_search::GlobToRegex("a}", GlobFlags::kBraceAlternation).has_value());
}

TEST_CASE("glob translation: character classes and escapes",
          "[tools_search][glob_matcher]") {
    CHECK(Matches(*tools_search::GlobToRegex("[a-c].h", GlobFlags::kNone), "b.h"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("[a-c].h", GlobFlags::kNone), "d.h"));
    CHECK(Matches(*tools_search::GlobToRegex("[!a].h", GlobFlags::kNone), "b.h"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex("[!a].h", GlobFlags::kNone), "a.h"));
    CHECK(Matches(*tools_search::GlobToRegex(R"(a\*.txt)", GlobFlags::kNone), "a*.txt"));
    CHECK(Matches(*tools_search::GlobToRegex("x.+", GlobFlags::kNone), "x.+"));  // regex meta escaped
    CHECK(tools_search::IsLiteralGlob("README"));
    CHECK_FALSE(tools_search::IsLiteralGlob("*.md"));
}

TEST_CASE("glob translation: backslash escapes work inside character classes",
          "[tools_search][glob_matcher][invariant]") {
    // `\]` inside a class is a literal member, not the terminator: the old
    // scan took the first `]` as the close, truncating the class (and
    // mangling everything after it).
    CHECK(Matches(*tools_search::GlobToRegex(R"([\]a].h)", GlobFlags::kNone), "].h"));
    CHECK(Matches(*tools_search::GlobToRegex(R"([\]a].h)", GlobFlags::kNone), "a.h"));
    CHECK_FALSE(Matches(*tools_search::GlobToRegex(R"([\]a].h)", GlobFlags::kNone), "b.h"));
    // POSIX first-position literals still hold.
    CHECK(Matches(*tools_search::GlobToRegex(R"([a\]b].h)", GlobFlags::kNone), "b.h"));
    // And a plain unterminated class still fails.
    CHECK_FALSE(tools_search::GlobToRegex(R"([a\])", GlobFlags::kNone).has_value());
}

TEST_CASE("glob translation: a class is the glob's, not RE2's", "[tools_search][glob_matcher]") {
    const auto glob = [](const char* pattern, GlobFlags flags = GlobFlags::kNone) {
        const auto regex = tools_search::GlobToRegex(pattern, flags);
        REQUIRE(regex.has_value());
        return *regex;
    };
    // A negated class never matches the separator.
    CHECK_FALSE(Matches(glob("a[!x]c"), "a/c"));
    CHECK(Matches(glob("a[!x]c"), "abc"));
    // An edge `-` stays a member, negated too.
    CHECK(Matches(glob("a[!-a]c"), "abc"));
    CHECK_FALSE(Matches(glob("a[!-a]c"), "a-c"));
    CHECK(Matches(glob("a[x-]c"), "a-c"));
    // An escape is the letter, not an RE2 class; a leading ^ is a member.
    CHECK(Matches(glob(R"([\d].h)"), "d.h"));
    CHECK_FALSE(Matches(glob(R"([\d].h)"), "1.h"));
    CHECK(Matches(glob("[^a].h"), "^.h"));
    CHECK(Matches(glob("[^a].h"), "a.h"));
    CHECK_FALSE(Matches(glob("[^a].h"), "b.h"));
    // A class inside braces is one member: its comma and brace split nothing.
    CHECK(Matches(glob("{a,[b,c]}.txt", GlobFlags::kBraceAlternation), ",.txt"));
    CHECK(Matches(glob("{a,[b,c]}.txt", GlobFlags::kBraceAlternation), "a.txt"));
    CHECK(Matches(glob("{a,[}]}", GlobFlags::kBraceAlternation), "}"));
}

// --- gitignore rules ---------------------------------------------------------

TEST_CASE("gitignore: basename patterns match at any depth", "[tools_search][gitignore]") {
    const auto set = tools_search::GitignoreSet::Parse("*.log\nbuild\n");
    CHECK(set.Match("a.log", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK(set.Match("sub/a.log", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK(set.Match("build", true) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK(set.Match("sub/build", true) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(set.Match("a.txt", false).has_value());
    // Basename `build` as a FILE: the rule matches it too (git semantics).
    CHECK(set.Match("x/build", false) == tools_search::GitignoreSet::Verdict::kIgnore);
}

TEST_CASE("gitignore: anchoring, dir-only and comments", "[tools_search][gitignore]") {
    const auto set = tools_search::GitignoreSet::Parse(
        "# comment\n/root-only\n/dir-only/\nsub/pair\n\\#literal\n\\!kept\n");
    CHECK(set.Match("root-only", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(set.Match("x/root-only", false).has_value());  // anchored
    CHECK(set.Match("dir-only", true) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(set.Match("dir-only", false).has_value());     // dir-only rule, file
    CHECK(set.Match("sub/pair", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(set.Match("other/pair", false).has_value());   // interior slash anchors
    CHECK(set.Match("#literal", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK(set.Match("!kept", false) == tools_search::GitignoreSet::Verdict::kIgnore);
}

TEST_CASE("gitignore: an escaped glob metacharacter stays literal, not double-processed",
          "[tools_search][gitignore]") {
    // Regression: the pattern was run through a hand-rolled Unescape() AND
    // THEN GlobToRegex (which already un-escapes as part of translating),
    // double-processing every escape. `\*.log` (a file literally named
    // "*.log") became the LIVE glob `*.log` and ignored every .log file
    // instead of matching only the one literal name.
    const auto set = tools_search::GitignoreSet::Parse("\\*.log\n");
    CHECK(set.Match("*.log", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(set.Match("a.log", false).has_value());  // NOT a live wildcard anymore

    // `foo\[1\]` (a literal name containing brackets) must not become the
    // character class `foo[1]` (which would match "foo1").
    const auto brackets = tools_search::GitignoreSet::Parse("foo\\[1\\]\n");
    CHECK(brackets.Match("foo[1]", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK_FALSE(brackets.Match("foo1", false).has_value());
}

TEST_CASE("gitignore: the last matching rule in a set decides (negation)",
          "[tools_search][gitignore]") {
    const auto set = tools_search::GitignoreSet::Parse("*.log\n!keep.log\n");
    CHECK(set.Match("a.log", false) == tools_search::GitignoreSet::Verdict::kIgnore);
    CHECK(set.Match("keep.log", false) == tools_search::GitignoreSet::Verdict::kKeep);
    // Order matters: negation first, pattern after, means still ignored.
    const auto reversed = tools_search::GitignoreSet::Parse("!keep.log\n*.log\n");
    CHECK(reversed.Match("keep.log", false) == tools_search::GitignoreSet::Verdict::kIgnore);
}

TEST_CASE("gitignore: deeper sets override shallower ones", "[tools_search][gitignore]") {
    tools_search::GitignoreStack stack;
    stack.Push(0, tools_search::GitignoreSet::Parse("*.log\n!root.log\n"));
    stack.Push(1, tools_search::GitignoreSet::Parse("!*.log\n"));
    // The depth-1 set re-includes every .log under it, overriding root.
    CHECK(stack.IsIgnored("sub/a.log", false) == false);
    CHECK(stack.IsIgnored("a.log", false) == true);  // root's own verdicts unaffected

    tools_search::GitignoreStack one_set;
    one_set.Push(0, tools_search::GitignoreSet::Parse("gen/**\n"));
    CHECK(one_set.IsIgnored("gen/x/y", false) == true);
    CHECK(one_set.IsIgnored("gen/x", true) == true);
    CHECK(one_set.IsIgnored("gen", true) == false);  // `gen/**` does not match gen itself
}

// --- tree walker ---------------------------------------------------------------

TEST_CASE("walker: deterministic order, always-skipped VCS dirs, file stats",
          "[tools_search][walker]") {
    Fixture f;
    f.Write("b.txt", "x");
    f.Write("a.txt", "x");
    f.Write(".git/config", "x");
    f.Write("sub/c.txt", "x");
    f.Write(".hg/store", "x");

    std::vector<std::string> rels;
    tools_search::WalkOptions options;
    const auto stats = tools_search::WalkTree(f.dir.path(), options,
                                              [&](const tools_search::WalkEntry& e) {
                                                  rels.push_back(e.rel_path);
                                                  return true;
                                              });
    REQUIRE(rels == std::vector<std::string>{"a.txt", "b.txt", "sub", "sub/c.txt"});
    CHECK(stats.files_seen == 3);
    CHECK(stats.dirs_seen == 1);
    CHECK_FALSE(stats.timed_out);
    CHECK_FALSE(stats.cancelled);
    CHECK_FALSE(stats.limit_stopped);
}

TEST_CASE("walker: applies gitignore files at every level", "[tools_search][walker]") {
    Fixture f;
    f.Write(".gitignore", "*.log\n/generated/\n");
    f.Write("keep.txt", "x");
    f.Write("no.log", "x");
    f.Write("generated/out.txt", "x");
    f.Write("sub/.gitignore", "*.log\n!special.log\n");
    f.Write("sub/special.log", "x");
    f.Write("sub/other.log", "x");

    std::vector<std::string> rels;
    tools_search::WalkOptions options;
    tools_search::WalkTree(f.dir.path(), options,
                           [&](const tools_search::WalkEntry& e) {
                               rels.push_back(e.rel_path);
                               return true;
                           });
    // Nested negation re-includes special.log only under sub/.
    REQUIRE(rels == std::vector<std::string>{".gitignore", "keep.txt", "sub",
                                             "sub/.gitignore", "sub/special.log"});
}

TEST_CASE("walker: prunes ignored directories and never follows symlinks",
          "[tools_search][walker]") {
    Fixture f;
    f.Write(".gitignore", "ignored/\n");
    f.Write("ignored/deep/file.txt", "x");  // nothing under an ignored dir survives
    f.Write("real/target.txt", "x");
    f.Write("link-dir", "placeholder");  // becomes a symlink below
    f.Write("link-file", "placeholder");

    std::filesystem::remove(f.dir.path() / "link-dir");
    std::filesystem::remove(f.dir.path() / "link-file");
    std::filesystem::create_directory_symlink(f.dir.path() / "real", f.dir.path() / "link-dir");
    std::filesystem::create_symlink(f.dir.path() / "real" / "target.txt",
                                    f.dir.path() / "link-file");

    std::vector<std::string> rels;
    tools_search::WalkOptions options;
    tools_search::WalkTree(f.dir.path(), options,
                           [&](const tools_search::WalkEntry& e) {
                               rels.push_back(e.rel_path);
                               return true;
                           });
    REQUIRE(rels == std::vector<std::string>{".gitignore", "real", "real/target.txt"});
}

TEST_CASE("walker: oversize files are skipped and counted", "[tools_search][walker]") {
    Fixture f;
    f.Write("big.txt", std::string(3000, 'x'));
    f.Write("small.txt", "x");
    tools_search::WalkOptions options;
    options.max_file_bytes = 1024;
    std::vector<std::string> rels;
    const auto stats = tools_search::WalkTree(f.dir.path(), options,
                                              [&](const tools_search::WalkEntry& e) {
                                                  rels.push_back(e.rel_path);
                                                  return true;
                                              });
    REQUIRE(rels == std::vector<std::string>{"small.txt"});
    CHECK(stats.skipped_oversize == 1);
}

TEST_CASE("walker: cancellation and the callback's own limit stop the walk",
          "[tools_search][walker]") {
    Fixture f;
    for (int i = 0; i < 50; ++i) f.Write("f" + std::to_string(i) + ".txt", "x");

    tools_search::WalkOptions options;
    int calls = 0;
    options.is_cancelled = [&calls] { return ++calls > 10; };
    const auto stats = tools_search::WalkTree(f.dir.path(), options,
                                              [](const tools_search::WalkEntry&) { return true; });
    CHECK(stats.cancelled);
    CHECK(stats.files_seen < 50);

    tools_search::WalkOptions limit_options;
    int seen = 0;
    const auto limit_stats = tools_search::WalkTree(
        f.dir.path(), limit_options, [&seen](const tools_search::WalkEntry&) {
            return ++seen < 5;
        });
    CHECK(limit_stats.limit_stopped);
    CHECK(limit_stats.files_seen == 4);
}

TEST_CASE("walker: timeout stops the walk and is reported", "[tools_search][walker]") {
    Fixture f;
    for (int i = 0; i < 4000; ++i) {
        f.Write("d" + std::to_string(i % 20) + "/f" + std::to_string(i) + ".txt", "x");
    }
    tools_search::WalkOptions options;
    options.timeout = std::chrono::milliseconds(1);
    const auto stats = tools_search::WalkTree(f.dir.path(), options,
                                              [](const tools_search::WalkEntry&) { return true; });
    CHECK(stats.timed_out);
}

// --- glob tool -----------------------------------------------------------------

TEST_CASE("glob: recursive pattern, mtime order, literal fast path",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("src/old.cpp", "x");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    f.Write("src/new.cpp", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "src/**/*.cpp"}}, ctx);
    CHECK_FALSE(result.is_error);
    // Newest first.
    CHECK(result.content_text.find("src/new.cpp") < result.content_text.find("src/old.cpp"));

    // Literal: no metacharacters, no walk needed.
    const auto literal = tool->execute({{"pattern", "src/new.cpp"}}, ctx);
    CHECK_FALSE(literal.is_error);
    CHECK(literal.content_text == "src/new.cpp\n");

    const auto missing = tool->execute({{"pattern", "src/nope.cpp"}}, ctx);
    CHECK_FALSE(missing.is_error);
    CHECK(missing.content_text == "No files found");
}

TEST_CASE("glob: head_limit truncates with a footer stating the total",
          "[tools_search][glob_tool]") {
    Fixture f;
    for (int i = 0; i < 10; ++i) f.Write("f" + std::to_string(i) + ".txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "*.txt"}, {"head_limit", 3}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("(10 total; showing newest 3.") != std::string::npos);
    // glob has no offset: the footer must not leave the model to rerun the
    // same call hoping for a next page.
    CHECK(result.content_text.find("No paging") != std::string::npos);
}

TEST_CASE("glob: max_results caps what is shown, never what is walked or counted",
          "[tools_search][glob_tool]") {
    // Regression: the walk used to STOP at glob_max_results matches in name
    // order, so the "total" was the cap and the "newest" were only the newest
    // of an alphabetical prefix. Now the whole tree is walked into a bounded
    // heap: the total is exact, the newest are the newest of everything, and
    // max_results caps only the rows returned.
    Fixture f;
    for (int i = 0; i < 10; ++i) f.Write("f" + std::to_string(i) + ".txt", "x");
    // Newest by mtime but LAST by name: a name-ordered prefix would miss it.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    f.Write("z_newest.txt", "x");
    f.settings.glob_max_results = 3;
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "*.txt"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.rfind("z_newest.txt\n", 0) == 0);  // first row
    CHECK(result.content_text.find("(11 total; showing newest 3.") != std::string::npos);
    // The configured default (200) over the ceiling is not the model's doing.
    CHECK(result.content_text.find("clipped") == std::string::npos);

    // A head_limit the model asked past the ceiling IS disclosed.
    const auto asked = tool->execute({{"pattern", "*.txt"}, {"head_limit", 1000}}, ctx);
    CHECK(asked.content_text.find("(11 total; showing newest 3.") != std::string::npos);
    // The cap's value, not its setting name (docs/PLUGINS.md "What a tool
    // tells the model").
    CHECK(asked.content_text.find("(head_limit clipped to the maximum of 3 results)") !=
          std::string::npos);
    CHECK(asked.content_text.find("max_results") == std::string::npos);
    CHECK(asked.content_text.find("configured") == std::string::npos);
    // At the cap, raising head_limit is no lever, so the footer does not offer it.
    CHECK(result.content_text.find("raise head_limit") == std::string::npos);
    CHECK(asked.content_text.find("raise head_limit") == std::string::npos);
    const auto under = tool->execute({{"pattern", "*.txt"}, {"head_limit", 2}}, ctx);
    CHECK(under.content_text.find("(11 total; showing newest 2. No paging: narrow pattern or "
                                  "path, or raise head_limit up to the cap.)") != std::string::npos);
}

TEST_CASE("glob: an out-of-int head_limit is clamped, not wrapped",
          "[tools_search][glob_tool]") {
    // get<int>() wrapped 4294967301 to 5: a silent five-row answer.
    Fixture f;
    for (int i = 0; i < 10; ++i) f.Write("f" + std::to_string(i) + ".txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result =
        tool->execute({{"pattern", "*.txt"}, {"head_limit", 4294967301LL}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(f.Lines(result).size() >= 10);
    CHECK(result.content_text.find("showing newest") == std::string::npos);
}

TEST_CASE("glob: an empty result caused by cancellation says so, not a flat negative",
          "[tools_search][glob_tool]") {
    // Regression: `if (matches.empty()) return {false, "No files found"}` ran
    // BEFORE checking the walker's own stats, so a cancelled/timed-out walk
    // with nothing collected yet reported a confident "No files found"
    // instead of admitting it never finished looking.
    Fixture f;
    for (int i = 0; i < 50; ++i) f.Write("f" + std::to_string(i) + ".txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    ctx.is_cancelled = [] { return true; };

    const auto result = tool->execute({{"pattern", "*.txt"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("No files found") != std::string::npos);
    CHECK(result.content_text.find("stopped early: cancelled") != std::string::npos);
}

TEST_CASE("glob: an unreadable directory is disclosed, not read as an empty tree",
          "[tools_search][glob_tool]") {
    // Regression: glob's notes covered timeouts, caps and permission rules
    // but not the walker's skipped_errors, so a tree whose only match sat in
    // an unreadable directory came back as a bare "No files found".
    if (::geteuid() == 0) SKIP("root bypasses directory permissions");
    Fixture f;
    f.Write("locked/a.txt", "x");
    const auto locked = f.dir.path() / "locked";
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto empty = tool->execute({{"pattern", "**/*.txt"}}, ctx);
    f.Write("b.txt", "x");
    const auto found = tool->execute({{"pattern", "**/*.txt"}}, ctx);
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);

    CHECK(empty.content_text ==
          "No files found (1 file(s)/director(ies) could not be read and were skipped)");
    CHECK(found.content_text ==
          "b.txt\n(1 file(s)/director(ies) could not be read and were skipped)\n");
}

TEST_CASE("glob: a gitignored or .git directory named as `path` is listed as asked",
          "[tools_search][glob_tool][gitignore]") {
    Fixture f;
    f.WriteIgnore("", "build/\n");
    f.Write("build/out.txt", "x");
    f.Write(".git/config", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->execute({{"pattern", "*"}, {"path", "build"}}, ctx).content_text ==
          "build/out.txt\n");
    CHECK(tool->execute({{"pattern", "*"}, {"path", ".git"}}, ctx).content_text ==
          ".git/config\n");
    // From the root both stay hidden.
    CHECK(tool->execute({{"pattern", "**/*.txt"}}, ctx).content_text == "No files found");
}

TEST_CASE("glob/grep: a subdirectory search still honors the project root's .gitignore",
          "[tools_search][glob_tool][gitignore]") {
    // Regression: WalkTree started with an EMPTY gitignore stack at whatever
    // root it was given, so a search scoped to a subdirectory never loaded
    // ancestor .gitignore files -- the project root's `build/` (unanchored,
    // matches at any depth in real git) excluded nothing inside `src/`.
    Fixture f;
    f.WriteIgnore("", "build/\n");
    f.Write("src/keep.txt", "x");
    f.Write("src/build/drop.txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "**/*.txt"}, {"path", "src"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("keep.txt") != std::string::npos);
    CHECK(result.content_text.find("drop.txt") == std::string::npos);
}

TEST_CASE("glob: invalid pattern is an error, not a silent empty result",
          "[tools_search][glob_tool]") {
    Fixture f;
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    CHECK(tool->execute({{"pattern", "a[b"}}, ctx).is_error);
    CHECK(tool->execute({{"pattern", ""}}, ctx).is_error);
    CHECK(tool->execute({{"pattern", 7}}, ctx).is_error);
}

TEST_CASE("glob: the literal fast path is confined to the search root",
          "[tools_search][glob_tool]") {
    // The fast path joins the pattern straight onto the confined root, so an
    // absolute pattern would replace the root and a ".." component would
    // escape it -- an existence oracle outside project_root from a ReadOnly
    // (pre-allowed) tool. Both must be rejected before the join.
    Fixture f;
    f.Write("src/main.cpp", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto absolute = tool->execute({{"pattern", "/etc/passwd"}}, ctx);
    CHECK(absolute.is_error);
    CHECK(absolute.content_text.find("etc/passwd") == std::string::npos);

    CHECK(tool->execute({{"pattern", "../../etc"}}, ctx).is_error);

    // An ordinary literal inside the root still takes the fast path.
    const auto literal = tool->execute({{"pattern", "src/main.cpp"}}, ctx);
    CHECK_FALSE(literal.is_error);
    CHECK(literal.content_text == "src/main.cpp\n");
}

TEST_CASE("glob: a search root below the project root prefixes its paths",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("src/old.cpp", "x");
    f.Write("src/nested/new.cpp", "x");
    f.Write("other/elsewhere.cpp", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "**/*.cpp"}, {"path", "src"}}, ctx);
    CHECK_FALSE(result.is_error);
    // Project-root-relative, NOT walk-root-relative: these are literal read
    // arguments -- the model pastes what it sees. (Negatives are line-anchored:
    // "nested/new.cpp" alone is a substring of the prefixed path.)
    CHECK(result.content_text.find("src/nested/new.cpp") != std::string::npos);
    CHECK(result.content_text.find("src/old.cpp") != std::string::npos);
    CHECK(result.content_text.find("\nnested/new.cpp\n") == std::string::npos);
    CHECK(result.content_text.find("\nold.cpp\n") == std::string::npos);
    CHECK(result.content_text.find("elsewhere.cpp") == std::string::npos);
}

TEST_CASE("glob: literal fast path with a sub-root search root is prefixed too",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("src/new.cpp", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "new.cpp"}, {"path", "src"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "src/new.cpp\n");
}

TEST_CASE("glob: a directory sorts by its own mtime, not after every file",
          "[tools_search][glob_tool]") {
    // Regression: directories were recorded with mtime 0, so a directory
    // created a second ago was listed below a file from last year while the
    // description promised newest first.
    Fixture f;
    const auto old_file = f.Write("old.txt", "x");
    std::filesystem::create_directories(f.dir.path() / "fresh");
    const auto now = std::filesystem::file_time_type::clock::now();
    std::filesystem::last_write_time(old_file, now - std::chrono::hours(24 * 365));
    std::filesystem::last_write_time(f.dir.path() / "fresh", now);
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto newer_dir = tool->execute({{"pattern", "*"}}, ctx);
    CHECK_FALSE(newer_dir.is_error);
    CHECK(newer_dir.content_text == "fresh/\nold.txt\n");

    // And an older directory still sorts below a newer file.
    std::filesystem::last_write_time(f.dir.path() / "fresh", now - std::chrono::hours(24 * 730));
    const auto older_dir = tool->execute({{"pattern", "*"}}, ctx);
    CHECK(older_dir.content_text == "old.txt\nfresh/\n");
}

TEST_CASE("glob/grep: a search root outside the project emits absolute paths",
          "[tools_search][glob_tool][grep_tool]") {
    // Regression: outside the project the prefix was empty, so a hit came
    // back walk-root-relative -- a bare `a.txt` that read resolves against
    // the project root, naming a different file (or none).
    Fixture f;
    TempDir outside;
    {
        std::ofstream(outside.path() / "a.txt") << "needle\n";
    }
    f.Write("a.txt", "other\n");
    const auto abs_root = std::filesystem::canonical(outside.path()).generic_string();
    auto ctx = f.Context();

    auto glob = tools_search::MakeGlobTool(f.settings);
    const auto listed = glob->execute({{"pattern", "*.txt"}, {"path", abs_root}}, ctx);
    CHECK_FALSE(listed.is_error);
    CHECK(listed.content_text == abs_root + "/a.txt\n");

    auto grep = tools_search::MakeGrepTool(f.settings);
    const auto found = grep->execute(
        {{"pattern", "needle"}, {"path", abs_root}}, ctx);
    CHECK_FALSE(found.is_error);
    CHECK(found.content_text == abs_root + "/a.txt:1:needle\n");

    // A file-valued outside root: its parent directory is the prefix.
    auto files = tools_search::MakeGrepFilesTool(f.settings);
    const auto file_root =
        files->execute({{"pattern", "needle"}, {"path", abs_root + "/a.txt"}}, ctx);
    CHECK(file_root.content_text == abs_root + "/a.txt:1\n");
}

// --- grep tool -----------------------------------------------------------------

TEST_CASE("grep_files: the files that match, with gitignore respected",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write(".gitignore", "skip/\n");
    f.Write("a.py", "alpha\n");
    f.Write("b.py", "beta\n");
    f.Write("c.md", "alpha beta\n");
    f.Write("skip/d.py", "alpha\n");

    auto tool = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();
    const auto result = tool->execute({{"pattern", "alpha"}, {"glob", "*.py"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "a.py:1\n");
    CHECK(result.content_text.find("c.md") == std::string::npos);
    CHECK(result.content_text.find("skip/d.py") == std::string::npos);
}

TEST_CASE("grep and glob withhold what ctx.path_permitted refuses, and say so",
          "[tools_search][grep_tool][glob_tool][permissions]") {
    // The executor supplies the predicate (see the integration cases below);
    // here a fake one proves the tools consult it per walked file and never
    // present a withheld file as "no matches".
    Fixture f;
    f.Write(".env", "SECRET=alpha\n");
    f.Write("sub/.env.local", "SECRET=alpha\n");
    f.Write("a.py", "alpha\n");
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto glob = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    ctx.path_permitted = [](const std::filesystem::path& p) {
        return p.filename().string().rfind(".env", 0) != 0;
    };

    const auto result = grep->execute({{"pattern", "alpha"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("a.py") != std::string::npos);
    CHECK(result.content_text.find("sub/.env.local") == std::string::npos);
    CHECK(result.content_text.find("2 file(s) withheld by permission rules") != std::string::npos);

    const auto only_withheld = grep->execute({{"pattern", "SECRET"}}, ctx);
    CHECK(only_withheld.content_text.rfind("No matches found\n", 0) == 0);
    CHECK(only_withheld.content_text.find("withheld by permission rules") != std::string::npos);

    const auto listed = glob->execute({{"pattern", "**/*"}}, ctx);
    CHECK(listed.content_text.find(".env") == std::string::npos);
    CHECK(listed.content_text.find("2 path(s) withheld by permission rules") != std::string::npos);
    CHECK(glob->execute({{"pattern", ".env"}}, ctx).content_text ==
          "No files found (1 path(s) withheld by permission rules)");

    // Without a predicate (no rules apply) nothing is withheld.
    ctx.path_permitted = nullptr;
    CHECK(glob->execute({{"pattern", ".env"}}, ctx).content_text == ".env\n");
}

TEST_CASE("grep: content mode with context and separators", "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("code.py", "one\ntwo\nmatch\ntwo\none\nmatch2\nend\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(
        {{"pattern", "match"}, {"context_before", 1},
         {"context_after", 1}},
        ctx);
    CHECK_FALSE(result.is_error);
    const auto lines = f.Lines(result);
    // Matches at lines 3 and 6 with one line of context each produce adjacent
    // blocks [2,4] and [5,7] -- a zero-line gap, so they merge into one block
    // [2,7] with no separator, like ripgrep.
    REQUIRE(lines.size() == 6);
    CHECK(lines[0] == "code.py-2:two");
    CHECK(lines[1] == "code.py:3:match");
    CHECK(lines[2] == "code.py-4:two");
    CHECK(lines[3] == "code.py-5:one");
    CHECK(lines[4] == "code.py:6:match2");
    CHECK(lines[5] == "code.py-7:end");
}

TEST_CASE("grep: content mode separates blocks that have a gap", "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("code.py", "match\n\n\n\n\nmatch\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(
        {{"pattern", "match"}, {"context_before", 1},
         {"context_after", 1}},
        ctx);
    const auto lines = f.Lines(result);
    // Blocks [1,2] and [5,6]: a three-line gap emits ripgrep's `--` separator.
    REQUIRE(lines.size() == 5);
    CHECK(lines[0] == "code.py:1:match");
    CHECK(lines[1] == "code.py-2:");
    CHECK(lines[2] == "--");
    CHECK(lines[3] == "code.py-5:");
    CHECK(lines[4] == "code.py:6:match");
}

TEST_CASE("grep: head_limit and offset count output lines, also inside a block",
          "[tools_search][grep_tool]") {
    // One unit for the whole call: a page may end inside a block, and the
    // next one goes on from the next line -- nothing is dropped or repeated.
    Fixture f;
    f.Write("code.py", "match\nmatch\nmatch\nmatch\nmatch\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto first = tool->execute({{"pattern", "match"}, {"head_limit", 2}}, ctx);
    CHECK_FALSE(first.is_error);
    auto lines = f.Lines(first);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "code.py:1:match");
    CHECK(lines[1] == "code.py:2:match");
    CHECK(lines[2] ==
          "(showing 1-2 of at least 5 lines (5 matching, in 1 files); re-run with offset=2 for "
          "more)");

    const auto second =
        tool->execute({{"pattern", "match"}, {"head_limit", 2}, {"offset", 2}}, ctx);
    lines = f.Lines(second);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "code.py:3:match");
    CHECK(lines[1] == "code.py:4:match");

    const auto last =
        tool->execute({{"pattern", "match"}, {"head_limit", 2}, {"offset", 4}}, ctx);
    lines = f.Lines(last);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "code.py:5:match");
    CHECK(lines[1] == "(showing 5-5 of 5 lines (5 matching, in 1 files))");
}

TEST_CASE("grep: context lines count toward head_limit like matching lines",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("code.py", "a\nmatch\nb\n\n\n\nc\nmatch\nd\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    // Two blocks of three lines: a limit of 4 cuts the second block after
    // its first line, and the separator is not a line.
    const auto result = tool->execute(
        {{"pattern", "match"}, {"context_before", 1}, {"context_after", 1}, {"head_limit", 4}},
        ctx);
    const auto lines = f.Lines(result);
    REQUIRE(lines.size() == 6);
    CHECK(lines[0] == "code.py-1:a");
    CHECK(lines[1] == "code.py:2:match");
    CHECK(lines[2] == "code.py-3:b");
    CHECK(lines[3] == "--");
    CHECK(lines[4] == "code.py-7:c");
    CHECK(lines[5].rfind("(showing 1-4 of at least 6 lines (2 matching", 0) == 0);

    // The next page starts at the cut, inside the block: no separator first.
    const auto next = tool->execute({{"pattern", "match"},
                                     {"context_before", 1},
                                     {"context_after", 1},
                                     {"offset", 4}},
                                    ctx);
    const auto rest = f.Lines(next);
    REQUIRE(rest.size() == 3);
    CHECK(rest[0] == "code.py:8:match");
    CHECK(rest[1] == "code.py-9:d");
}

TEST_CASE("grep: an offset landing inside a block does not double-drop a later file",
          "[tools_search][grep_tool]") {
    // Regression: an offset that ended inside one file's block was applied
    // again to a later file, so b.py's real match was skipped and never
    // rendered at all.
    Fixture f;
    // File A: one block of 3 consecutive matches, two of them behind the
    // offset. File B: one match that must not be swallowed by it.
    f.Write("a.py", "match\nmatch\nmatch\n");
    f.Write("b.py", "match\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(
        {{"pattern", "match"}, {"offset", 2}}, ctx);
    CHECK_FALSE(result.is_error);
    const auto lines = f.Lines(result);
    int match_lines = 0;
    for (const auto& line : lines) {
        if (line.find(":match") != std::string::npos) ++match_lines;
    }
    // The offset counts lines: a.py's third line, then b.py's match.
    CHECK(match_lines == 2);
    bool has_b = false;
    for (const auto& line : lines) {
        if (line.rfind("b.py:", 0) == 0) has_b = true;
    }
    CHECK(has_b);
}

TEST_CASE("grep_files: one path:N line per file, N its matching lines",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("a.txt", "hit\nmiss\nhit\n");
    f.Write("b.txt", "miss\n");
    auto tool = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "hit"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "a.txt:2\n");
}

TEST_CASE("grep: paths are project-root-relative whatever the search root",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("sub/a.py", "alpha\nmore\nalpha\n");
    f.Write("sub/code.py", "one\nmatch\n");
    f.Write("other/b.py", "alpha\n");
    f.Write("sub/solo.txt", "hit\nmiss\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    auto files_tool = tools_search::MakeGrepFilesTool(f.settings);
    // grep_files.
    const auto files = files_tool->execute({{"pattern", "alpha"}, {"path", "sub"}}, ctx);
    CHECK_FALSE(files.is_error);
    CHECK(files.content_text.find("sub/a.py") != std::string::npos);
    CHECK(files.content_text.find("\na.py:") == std::string::npos);  // not walk-root-relative
    CHECK(files.content_text.find("b.py") == std::string::npos);    // not under the search root

    // grep: the line's path carries the prefix too.
    const auto content = tool->execute(
        {{"pattern", "match"}, {"path", "sub"}}, ctx);
    CHECK_FALSE(content.is_error);
    CHECK(content.content_text.find("sub/code.py:2:match") != std::string::npos);

    CHECK(files.content_text == "sub/a.py:2\n");

    // A FILE as the search root: the walker reports it under its bare
    // filename, so the prefix must be the file's PARENT -- "sub/solo.txt",
    // never "sub/solo.txt/solo.txt".
    const auto file_root = tool->execute(
        {{"pattern", "hit"}, {"path", "sub/solo.txt"}}, ctx);
    CHECK_FALSE(file_root.is_error);
    CHECK(file_root.content_text.find("sub/solo.txt:1:hit") != std::string::npos);
    CHECK(file_root.content_text.find("sub/solo.txt/") == std::string::npos);
}

TEST_CASE("grep: case insensitivity and binary/oversize skips",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.settings.grep_max_file_bytes = 1024;  // the test's "huge" file is over this
    f.Write("Mixed.txt", "Hello\n");
    f.Write("bin.dat", std::string("ab\0cd", 5));
    f.Write("huge.txt", std::string(4000, 'x') + "needle");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto insensitive =
        tool->execute({{"pattern", "hello"}, {"case_insensitive", true}}, ctx);
    CHECK_FALSE(insensitive.is_error);
    CHECK(insensitive.content_text.find("Mixed.txt") != std::string::npos);

    const auto sensitive = tool->execute({{"pattern", "hello"}}, ctx);
    // Nothing matched -- but the oversize skip is still disclosed; a bare
    // "No matches found" over a partial walk would be a false negative.
    CHECK(sensitive.content_text.find("Mixed.txt") == std::string::npos);
    CHECK(sensitive.content_text.find("skipped: larger than") != std::string::npos);

    // Binary file skipped entirely; oversize file skipped and disclosed.
    const auto result = tool->execute({{"pattern", "needle"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("bin.dat") == std::string::npos);
    CHECK(result.content_text.find("skipped: larger than") != std::string::npos);
}

TEST_CASE("grep_files: head_limit truncates with a footer and a re-run hint",
          "[tools_search][grep_tool]") {
    Fixture f;
    for (int i = 0; i < 10; ++i) f.Write("f" + std::to_string(i) + ".txt", "needle\n");
    auto tool = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "needle"}, {"head_limit", 4}}, ctx);
    CHECK_FALSE(result.is_error);
    const auto lines = f.Lines(result);
    // The walk stops at the budget, so the total is an honest lower bound.
    REQUIRE(lines.size() == 5);
    CHECK(lines.back() == "(showing 1-4 of at least 5 files; re-run with offset=4 for more)");

    // Offset pages forward.
    const auto page2 = tool->execute(
        {{"pattern", "needle"}, {"head_limit", 4}, {"offset", 4}}, ctx);
    CHECK(page2.content_text.find("f4.txt") != std::string::npos);
    CHECK(page2.content_text.find("f3.txt") == std::string::npos);
}

TEST_CASE("grep, grep_files, glob: a whole-number float is an integer, as read takes it",
          "[tools_search][grep_tool][glob_tool]") {
    // JSON Schema's "integer" is a number with no fractional part: a model
    // that writes `"head_limit": 2.0` is right. The search tools refused it
    // while read accepted it; they share read's check and conversion now.
    Fixture f;
    f.Write("code.py", "a\nmatch\nb\nmatch\nc\nmatch\n");
    for (int i = 0; i < 4; ++i) f.Write("f" + std::to_string(i) + ".txt", "match\n");
    auto ctx = f.Context();

    auto grep = tools_search::MakeGrepTool(f.settings);
    const auto lines = grep->execute({{"pattern", "match"},
                                      {"glob", "*.py"},
                                      {"context_before", 1.0},
                                      {"context_after", 0.0},
                                      {"head_limit", 2.0},
                                      {"offset", 2.0}},
                                     ctx);
    REQUIRE_FALSE(lines.is_error);
    // Output lines 3-4 of the one merged block (lines 1-6): a context line,
    // then a match.
    CHECK(f.Lines(lines).at(0) == "code.py-3:b");
    CHECK(f.Lines(lines).at(1) == "code.py:4:match");

    auto grep_files = tools_search::MakeGrepFilesTool(f.settings);
    const auto files =
        grep_files->execute({{"pattern", "match"}, {"head_limit", 2.0}, {"offset", 1.0}}, ctx);
    REQUIRE_FALSE(files.is_error);
    CHECK(files.content_text.find("(showing 2-3 of at least") != std::string::npos);

    auto glob = tools_search::MakeGlobTool(f.settings);
    const auto paths = glob->execute({{"pattern", "*.txt"}, {"head_limit", 2.0}}, ctx);
    REQUIRE_FALSE(paths.is_error);
    CHECK(paths.content_text.find("(4 total; showing newest 2.") != std::string::npos);

    // A fractional number is still not an integer, and a wrong type is named
    // the schema's way, as read names it.
    const auto fractional = glob->execute({{"pattern", "*.txt"}, {"head_limit", 2.5}}, ctx);
    CHECK(fractional.is_error);
    CHECK(fractional.content_text == "`head_limit` must be an integer, got number");
    const auto stringly = grep->execute({{"pattern", "match"}, {"offset", "2"}}, ctx);
    CHECK(stringly.is_error);
    CHECK(stringly.content_text == "`offset` must be an integer, got string");
    CHECK(grep_files->execute({{"pattern", "match"}, {"path", 7}}, ctx).content_text ==
          "`path` must be a string, got integer");
}

TEST_CASE("grep: RE2 rejects pathological patterns in linear time -- invalid ones error",
          "[tools_search][grep_tool]") {
    Fixture f;
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto result = tool->execute({{"pattern", "(unclosed"}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("invalid regex") != std::string::npos);
}

TEST_CASE("grep: model-authored wrong types are errors, not crashes",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("a.txt", "x\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->execute({{"pattern", "x"}, {"case_insensitive", "yes"}}, ctx).is_error);
    CHECK(tool->execute({{"pattern", "x"}, {"head_limit", "ten"}}, ctx).is_error);
    CHECK(tool->execute({{"pattern", "x"}, {"context_before", "two"}}, ctx).is_error);
    CHECK(tool->execute({{"pattern", "x"}, {"path", 1}}, ctx).is_error);
    // No combination of valid fields is refused.
    CHECK_FALSE(tool->execute({{"pattern", "x"}, {"context_before", 2}}, ctx).is_error);
}

TEST_CASE("grep: cancellation mid-walk returns partial results marked as such",
          "[tools_search][grep_tool]") {
    Fixture f;
    for (int i = 0; i < 200; ++i) f.Write("f" + std::to_string(i) + ".txt", "needle\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    int polls = 0;
    // Past the root's listing (a poll per entry), so some files are read.
    ctx.is_cancelled = [&polls] { return ++polls > 250; };

    const auto result = tool->execute({{"pattern", "needle"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("(stopped early: cancelled)") != std::string::npos);
    REQUIRE(result.content_text.find("needle") != std::string::npos);
    CHECK(result.content_text.find("at least") != std::string::npos);
}

TEST_CASE("grep: a cancelled run with nothing found shows no zero count",
          "[tools_search][grep_tool]") {
    // Regression: it printed "(showing 0 of at least 0 lines)".
    Fixture f;
    for (int i = 0; i < 50; ++i) f.Write("f" + std::to_string(i) + ".txt", "hay\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    ctx.is_cancelled = [] { return true; };

    const auto result = tool->execute({{"pattern", "needle"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("(stopped early: cancelled)") != std::string::npos);
    CHECK(result.content_text.find("of at least 0") == std::string::npos);
}

TEST_CASE("grep: a file path as the search root searches that file",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("solo.txt", "hit\nmiss\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(
        {{"pattern", "hit"}, {"path", "solo.txt"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("solo.txt:1:hit") != std::string::npos);
}

TEST_CASE("grep: streams output through the tool context", "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("a.txt", "hit\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    std::string streamed;
    ctx.emit_output = [&](std::string_view chunk) { streamed.append(chunk); };

    (void)tool->execute({{"pattern", "hit"}}, ctx);
    CHECK(streamed.find("a.txt:1:hit\n") != std::string::npos);
}

// --- settings ------------------------------------------------------------------

TEST_CASE("search settings: absent values keep defaults, invalid ones are refused",
          "[tools_search][settings]") {
    CHECK(tools_search::ParseSearchSettings(nlohmann::json::object()).grep_max_results == 1000);

    const auto custom = tools_search::ParseSearchSettings(nlohmann::json{
        {"grep", {{"timeout_ms", 5000}}}, {"glob", {{"default_limit", 42}}}});
    CHECK(custom.grep_timeout_ms == 5000);
    CHECK(custom.glob_default_limit == 42);

    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(tools_search::ParseSearchSettings({{"grep", {{"max_results", -3}}}}),
                      ContainsSubstring("plugins.d/tools-search.json: grep.max_results: must be at least 1"));
    // A float is refused, never truncated (99.9 -> 99).
    CHECK_THROWS_WITH(
        tools_search::ParseSearchSettings({{"grep", {{"default_head_limit", 99.9}}}}),
        ContainsSubstring("grep.default_head_limit: must be an integer"));
    CHECK_THROWS_WITH(tools_search::ParseSearchSettings({{"grap", nlohmann::json::object()}}),
                      ContainsSubstring("grap: unknown field"));
}

// --- executor integration ------------------------------------------------------

TEST_CASE("search tools declare their paths so the executor classifies them",
          "[tools_search][confinement]") {
    Fixture f;
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto grep_files = tools_search::MakeGrepFilesTool(f.settings);
    auto glob = tools_search::MakeGlobTool(f.settings);

    CHECK(grep->path_confinement_supported());
    CHECK(grep_files->path_confinement_supported());
    CHECK(grep_files->ExtractPath({{"path", "src"}}) == std::optional<std::string>{"src"});
    CHECK(grep->ExtractPath({{"path", "src"}}) == std::optional<std::string>{"src"});
    CHECK(grep->ExtractPath({}) == std::nullopt);  // default root, nothing to classify
    CHECK(glob->path_confinement_supported());
    CHECK(glob->ExtractPath({{"pattern", "x"}, {"path", "src"}}) ==
          std::optional<std::string>{"src"});

    // Both only read: the plugin's spec allows them by default and declares
    // them path-confined, so the out-of-workdir fold is what asks when the
    // search root escapes the project.
    const auto spec = tools_search::MakePermissionSpec();
    CHECK(spec.out_of_workdir == tools::PermissionMode::Ask);
    // grep_files reads content as grep does: the same dotenv deny.
    const auto files_rule =
        std::find_if(spec.tools.begin(), spec.tools.end(),
                     [](const auto& candidate) { return candidate.tool == "grep_files"; });
    REQUIRE(files_rule != spec.tools.end());
    CHECK(files_rule->deny == std::vector<std::string>{"**/.env", "**/.env.*"});
    for (const auto* tool : {grep.get(), grep_files.get(), glob.get()}) {
        const auto entry =
            std::find_if(spec.tools.begin(), spec.tools.end(),
                         [&](const auto& candidate) { return candidate.tool == tool->spec().name; });
        REQUIRE(entry != spec.tools.end());
        CHECK(entry->mode == tools::PermissionMode::AlwaysAllow);
        CHECK(entry->path_confined);
    }
}

TEST_CASE("brace expansion is translation-capped, however deeply the model nests",
          "[tools_search][invariant]") {
    // Nested `{a,b}` alternation used to DOUBLE the translated output per
    // level: a ~320-byte pattern reached a 2^40-byte string before RE2 ever
    // saw it, defeating the linear-time guarantee the dependency was added
    // for -- the blowup was in the TRANSLATOR, which the walk timeout does
    // not cover. Depth 16 and a 64 KiB translation make the refusal
    // unreachable-from-legitimate use and bounded everywhere else.
    std::string pattern;
    for (int i = 0; i < 40; ++i) pattern += "{{a,b},";
    pattern += "x";
    for (int i = 0; i < 40; ++i) pattern += "}";

    const auto started = std::chrono::steady_clock::now();
    const auto translated = GlobToRegex(pattern, GlobFlags::kBraceAlternation);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK_FALSE(translated.has_value());
    CHECK(elapsed < std::chrono::seconds(2));
}

TEST_CASE("a pattern longer than the translation cap is refused before it is translated",
          "[tools_search][invariant]") {
    // The answer is the cap's; what changed is the memory: a segment is
    // translated whole before the cap is checked, so a long run of `*` grew
    // the output five-fold first. A pattern within the cap still translates.
    CHECK_FALSE(GlobToRegex(std::string(tools_search::kMaxTranslatedBytes + 1, '*'),
                            GlobFlags::kNone)
                    .has_value());
    CHECK(GlobToRegex(std::string(tools_search::kMaxTranslatedBytes, 'a'), GlobFlags::kNone)
              .has_value());
}

// --- permission disclosure ----------------------------------------------------
//
// Regression: the base Tool::Disclose default named only the tool
// ("glob"/"grep"), never the pattern or search root -- both allowed by
// default, but an out-of-workdir path or a stricter operator rule still
// raises this prompt, and it should say what it's about to read.

TEST_CASE("glob discloses the pattern and search root", "[tools_search][glob_tool][disclosure]") {
    Fixture f;
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({{"pattern", "*.cpp"}, {"path", "src"}}, ctx);
    CHECK(disclosure.summary.find("*.cpp") != std::string::npos);
    CHECK(disclosure.summary.find("src") != std::string::npos);
}

TEST_CASE("glob's disclosure defaults the search root to '.'", "[tools_search][glob_tool][disclosure]") {
    Fixture f;
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({{"pattern", "*.cpp"}}, ctx);
    CHECK(disclosure.summary.find("*.cpp") != std::string::npos);
    CHECK(disclosure.summary.find(".") != std::string::npos);
}

TEST_CASE("grep discloses the pattern and search root", "[tools_search][grep_tool][disclosure]") {
    Fixture f;
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({{"pattern", "TODO"}, {"path", "src"}}, ctx);
    CHECK(disclosure.summary.find("TODO") != std::string::npos);
    CHECK(disclosure.summary.find("src") != std::string::npos);
}

// --- review wave: ancestor anchoring, literal glob, pre-filter, clamps --------

TEST_CASE("walker: ancestor .gitignore patterns keep their anchoring",
          "[tools_search][walker][gitignore]") {
    // Ancestor sets used to be applied as if they lived IN the walk root, so
    // a root `/build` (only the top-level build/) ignored `src/build`, and a
    // root `docs/*.md` never matched under a walk rooted at `docs`.
    Fixture f;
    f.WriteIgnore("", "/build\ndocs/*.md\n");
    f.Write("src/build/keep.txt", "x");
    f.Write("docs/drop.md", "x");
    f.Write("docs/keep.txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto src = tool->execute({{"pattern", "**/*"}, {"path", "src"}}, ctx);
    CHECK(src.content_text.find("src/build/keep.txt") != std::string::npos);

    const auto docs = tool->execute({{"pattern", "**/*"}, {"path", "docs"}}, ctx);
    CHECK(docs.content_text.find("docs/keep.txt") != std::string::npos);
    CHECK(docs.content_text.find("drop.md") == std::string::npos);
}

TEST_CASE("walker: a walk rooted inside an ignored directory searches it as asked",
          "[tools_search][walker][gitignore]") {
    // The model named the ignored tree explicitly; ancestor rules that would
    // ignore everything in it are not applied, its own rules still are.
    Fixture f;
    f.WriteIgnore("", "build/\n");
    f.Write("build/out/a.txt", "needle\n");
    f.WriteIgnore("build/out", "*.tmp\n");
    f.Write("build/out/b.tmp", "needle\n");
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = grep->execute({{"pattern", "needle"}, {"path", "build/out"}}, ctx);
    CHECK(result.content_text.find("build/out/a.txt") != std::string::npos);
    CHECK(result.content_text.find("b.tmp") == std::string::npos);

    // From the root, the ignored tree stays ignored.
    const auto root = grep->execute({{"pattern", "needle"}}, ctx);
    CHECK(root.content_text.find("a.txt") == std::string::npos);
}

TEST_CASE("walker: a nearer ancestor's re-include keeps the ancestor rules",
          "[tools_search][walker][gitignore]") {
    // Regression: the root's `build/` ended the ancestor check before
    // a/.gitignore's `!build/` was read, so every ancestor rule was dropped.
    Fixture f;
    f.WriteIgnore("", "build/\n*.tmp\n");
    f.WriteIgnore("a", "!build/\n");
    f.Write("a/build/x/keep.txt", "needle\n");
    f.Write("a/build/x/drop.tmp", "needle\n");
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto result = grep->execute({{"pattern", "needle"}, {"path", "a/build/x"}}, ctx);
    CHECK(result.content_text.find("keep.txt") != std::string::npos);
    CHECK(result.content_text.find("drop.tmp") == std::string::npos);
}

TEST_CASE("walker: a .gitignore cut at the cap drops the cut rule", "[tools_search][walker]") {
    // Regression: `dist/generated/` cut to `dist` ignored all of dist.
    Fixture f;
    std::string ignore(tools_search::kMaxGitignoreBytes - 5, '#');
    ignore += "\ndist/generated/\n";
    f.WriteIgnore("", ignore);
    f.Write("dist/keep.txt", "needle\n");
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    CHECK(grep->execute({{"pattern", "needle"}}, ctx).content_text.find("dist/keep.txt") !=
          std::string::npos);
}

TEST_CASE("glob: the literal fast path does not follow a symlinked directory out of the root",
          "[tools_search][glob_tool]") {
    Fixture f;
    TempDir outside;
    std::ofstream(outside.path() / "secret.txt") << "x";
    std::error_code ec;
    std::filesystem::create_directory_symlink(outside.path(), f.dir.path() / "link", ec);
    REQUIRE_FALSE(ec);
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    // Existing and missing outside files answer identically: no oracle.
    CHECK(tool->execute({{"pattern", "link/secret.txt"}}, ctx).content_text == "No files found");
    CHECK(tool->execute({{"pattern", "link/nope.txt"}}, ctx).content_text == "No files found");
}

TEST_CASE("glob: a literal pattern sees exactly what a wildcard would",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.WriteIgnore("", "build/\n");
    f.Write("build/out.txt", "x");
    f.Write(".git/config", "x");
    f.Write("src/keep.txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    // Ignored and VCS-internal paths stay hidden, as they do from `**/*`.
    CHECK(tool->execute({{"pattern", "build/out.txt"}}, ctx).content_text == "No files found");
    CHECK(tool->execute({{"pattern", ".git/config"}}, ctx).content_text == "No files found");
    // A literal directory ends in `/`, like every listed directory; the
    // spelling of the literal does not matter.
    CHECK(tool->execute({{"pattern", "src"}}, ctx).content_text == "src/\n");
    CHECK(tool->execute({{"pattern", "./src/keep.txt"}}, ctx).content_text == "src/keep.txt\n");

    // An operator-permitted search root outside the project finds its file.
    TempDir outside;
    std::ofstream(outside.path() / "data.txt") << "x";
    const auto found =
        tool->execute({{"pattern", "data.txt"}, {"path", outside.path().string()}}, ctx);
    CHECK_FALSE(found.is_error);
    CHECK(found.content_text.find("data.txt\n") != std::string::npos);
}

TEST_CASE("glob: a literal pattern naming a file-valued path finds that file",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("src/solo.txt", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->execute({{"pattern", "solo.txt"}, {"path", "src/solo.txt"}}, ctx).content_text ==
          "src/solo.txt\n");
    CHECK(tool->execute({{"pattern", "other.txt"}, {"path", "src/solo.txt"}}, ctx).content_text ==
          "No files found");
}

TEST_CASE("grep: the whole-buffer pre-filter never drops a line-anchored match",
          "[tools_search][grep_tool]") {
    // The pre-filter runs in (?m) mode; patterns whose meaning differs
    // between one line and the whole buffer (\A, \z, a flag group turning
    // multi-line off) bypass it. Every one of these must find line 2.
    Fixture f;
    f.Write("a.txt", "foo\nbar\nbaz\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    for (const char* pattern : {"^bar$", "\\Abar", "bar\\z", "(?-m)^bar$", "(?i)^BAR", "r$"}) {
        INFO(pattern);
        const auto result =
            tool->execute({{"pattern", pattern}}, ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text.find("a.txt:2:bar") != std::string::npos);
    }
    // And a miss is still a miss.
    CHECK(tool->execute({{"pattern", "^ar"}}, ctx).content_text == "No matches found");
}

TEST_CASE("grep_files counts every matching line of a file",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("a.txt", "hit\nhit\nhit\n");
    auto tool = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->execute({{"pattern", "hit"}}, ctx).content_text == "a.txt:3\n");
}

TEST_CASE("grep: out-of-int numeric fields are clamped, not wrapped",
          "[tools_search][grep_tool]") {
    Fixture f;
    for (int i = 0; i < 6; ++i) f.Write("f" + std::to_string(i) + ".txt", "hit\n");
    f.settings.grep_max_results = 100;
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    // 4294967301 used to wrap to 5 -- one file silently missing.
    const auto result = tool->execute({{"pattern", "hit"}, {"head_limit", 4294967301LL}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("f5.txt") != std::string::npos);
    CHECK(result.content_text.find("(head_limit clipped to the maximum of 100 results)") !=
          std::string::npos);
    CHECK(result.content_text.find("grep_max_results") == std::string::npos);

    // A huge offset is past everything, not wrapped to a small skip.
    const auto skipped = tool->execute({{"pattern", "hit"}, {"offset", 4294967297LL}}, ctx);
    CHECK(skipped.content_text.rfind("nothing at offset", 0) == 0);

    // A huge context is clamped to the configured maximum, not wrapped negative.
    CHECK_FALSE(tool->execute({{"pattern", "hit"},
                               {"context_after", 4294967297LL}},
                              ctx)
                    .is_error);
}

TEST_CASE("grep: a context request over the ceiling is clipped and says so",
          "[tools_search][grep_tool]") {
    // A silent clamp reads as "the file has no more lines around the match".
    Fixture f;
    f.Write("a.txt", "one\ntwo\nhit\nfour\nfive\n");
    f.settings.grep_max_context_lines = 1;
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto clipped = tool->execute(
        {{"pattern", "hit"}, {"context_before", 5}}, ctx);
    REQUIRE_FALSE(clipped.is_error);
    CHECK(clipped.content_text.find("a.txt-2:two") != std::string::npos);
    CHECK(clipped.content_text.find("one") == std::string::npos);
    CHECK(clipped.content_text.find(
              "(context_before/context_after clipped to the maximum of 1 line(s))") !=
          std::string::npos);
    CHECK(clipped.content_text.find("grep_max_context_lines") == std::string::npos);
    CHECK(clipped.content_text.find("configured") == std::string::npos);

    // Within the ceiling: no note.
    const auto within = tool->execute(
        {{"pattern", "hit"}, {"context_after", 1}}, ctx);
    REQUIRE_FALSE(within.is_error);
    CHECK(within.content_text.find("clipped") == std::string::npos);
}

// --- permission rules per walked file (executor integration) ------------------

namespace {

std::string TextOf(const llm::ToolResultBlock& block) {
    return std::get<llm::TextBlock>(block.content.front()).text;
}

struct RulesFixture : Fixture {
    tools::ToolRegistry registry;

    RulesFixture() {
        Write(".env", "needle\n");
        Write("a.txt", "needle\n");
        Write("secrets/key.txt", "needle\n");
        Write("confidential/plan.txt", "needle\n");
        registry.Register(tools_search::MakeGrepTool(settings));
        registry.Register(tools_search::MakeGlobTool(settings));
    }

    // The production shape: the plugin's spec under an operator slice with
    // rules for grep. A layer's `deny` REPLACES the spec's dotenv default, so
    // the operator restates it to keep it. (Not "**/private/**": a macOS
    // temp dir canonicalizes under /private.)
    tools::PermissionPolicy Policy(std::string_view grep_default = "allow") const {
        const auto spec = tools_search::MakePermissionSpec();
        const nlohmann::json slice = {
            {"grep",
             {{"default", grep_default},
              {"deny", {"**/.env", "**/.env.*", "**/secrets/**"}},
              {"ask", nlohmann::json::array({"**/confidential/**"})}}}};
        const auto operator_slice =
            tools::ParseStandardSlice(spec, slice, "plugins.d/tools-search.json");
        tools::PermissionPolicy policy;
        policy.tools = tools::ResolveSpec(spec, "tools-search", &operator_slice, nullptr);
        return policy;
    }
};

}  // namespace

TEST_CASE("executor: a tree-wide grep withholds files the path rules deny or would ask about",
          "[tools_search][permissions][integration]") {
    RulesFixture f;
    testing::UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, f.Policy(), tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto block = executor.Run("t1", "grep", {{"pattern", "needle"}}, ctx);
    CHECK_FALSE(block.is_error);
    CHECK_FALSE(checker.called);  // the call itself was allowed outright
    const auto text = TextOf(block);
    CHECK(text.find("a.txt") != std::string::npos);
    CHECK(text.find(".env") == std::string::npos);                 // default deny
    CHECK(text.find("secrets/key.txt") == std::string::npos);      // operator deny
    CHECK(text.find("confidential/plan.txt") == std::string::npos);  // operator ask
    CHECK(text.find("3 file(s) withheld by permission rules") != std::string::npos);
    CHECK_FALSE(ctx.path_permitted);  // cleared once execute() returned
}

TEST_CASE("executor: naming an ask-pattern file directly still prompts, then searches it",
          "[tools_search][permissions][integration]") {
    RulesFixture f;
    testing::AlwaysAllowPermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, f.Policy(), tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();

    // The file itself, as the footer says: the ask pattern matches it, so the
    // call prompts, and the approval covers exactly that file.
    const auto block = executor.Run(
        "t1", "grep", {{"pattern", "needle"}, {"path", "confidential/plan.txt"}}, ctx);
    CHECK(checker.seen.size() == 1);
    CHECK(TextOf(block).find("confidential/plan.txt") != std::string::npos);

    // `dir/**` covers the directory itself too, so rooting there prompts as
    // well (it once asked nothing and withheld every file in it), and the
    // approval searches it.
    const auto dir = executor.Run(
        "t2", "grep", {{"pattern", "needle"}, {"path", "confidential"}}, ctx);
    CHECK(checker.seen.size() == 2);
    CHECK(TextOf(dir).find("confidential/plan.txt:1:needle") != std::string::npos);
}

TEST_CASE("executor: no pattern rules for a tool means no per-file predicate at all",
          "[tools_search][permissions][integration]") {
    RulesFixture f;
    testing::UnreachablePermissionChecker checker;
    // glob's spec has no default deny globs and the operator wrote none.
    tools::ToolExecutor executor(f.registry, checker, f.Policy(), tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Prepare("t1", "glob", {{"pattern", "**/*"}}, ctx).path_permitted);
    CHECK(executor.Prepare("t2", "grep", {{"pattern", "x"}}, ctx).path_permitted);
}

TEST_CASE("executor: an approved outside walk still withholds what the outside rule denies",
          "[tools_search][permissions][integration]") {
    // Rooted outside the project, a walk's files are outside too: the
    // out_of_workdir deny pattern must withhold them as it would refuse a
    // direct call, not only the call rule's patterns.
    RulesFixture f;
    testing::TempDir elsewhere;
    const auto outside = std::filesystem::canonical(elsewhere.path());
    std::filesystem::create_directories(outside / "vault");
    std::ofstream(outside / "open.txt") << "needle\n";
    std::ofstream(outside / "vault" / "key.txt") << "needle\n";

    const auto spec = tools_search::MakePermissionSpec();
    const nlohmann::json slice = {
        {"grep",
         {{"default", "allow"},
          {"out_of_workdir", {{"default", "allow"}, {"deny", {(outside / "vault" / "**").string()}}}}}}};
    const auto operator_slice =
        tools::ParseStandardSlice(spec, slice, "plugins.d/tools-search.json");
    tools::PermissionPolicy policy;
    policy.tools = tools::ResolveSpec(spec, "tools-search", &operator_slice, nullptr);

    testing::UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, policy, tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto text = TextOf(
        executor.Run("t1", "grep", {{"pattern", "needle"}, {"path", outside.string()}}, ctx));
    CHECK(text.find("open.txt") != std::string::npos);
    CHECK(text.find("key.txt") == std::string::npos);
    CHECK(text.find("1 file(s) withheld") != std::string::npos);
}

TEST_CASE("executor: a root approved under one ask pattern does not cover another's files",
          "[tools_search][permissions][integration]") {
    // The root asked as `<dir>/*`; a file under it falls to `**/*.key`. The
    // approval was for the root's pattern, not for the file the other
    // pattern demands a prompt about by name.
    RulesFixture f;
    testing::TempDir elsewhere;
    const auto outside = std::filesystem::canonical(elsewhere.path());
    std::filesystem::create_directories(outside / "sub");
    std::ofstream(outside / "sub" / "plain.txt") << "needle\n";
    std::ofstream(outside / "sub" / "id.key") << "needle\n";

    const auto spec = tools_search::MakePermissionSpec();
    const nlohmann::json slice = {
        {"grep",
         {{"default", "allow"},
          {"out_of_workdir",
           {{"default", "allow"}, {"ask", {(outside / "*").string(), "**/*.key"}}}}}}};
    const auto operator_slice =
        tools::ParseStandardSlice(spec, slice, "plugins.d/tools-search.json");
    tools::PermissionPolicy policy;
    policy.tools = tools::ResolveSpec(spec, "tools-search", &operator_slice, nullptr);

    testing::AlwaysAllowPermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, policy, tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto text = TextOf(executor.Run(
        "t1", "grep", {{"pattern", "needle"}, {"path", (outside / "sub").string()}}, ctx));
    CHECK(checker.seen.size() == 1);  // the root's own ask pattern prompted
    CHECK(text.find("plain.txt") != std::string::npos);
    CHECK(text.find("id.key") == std::string::npos);
    CHECK(text.find("1 file(s) withheld") != std::string::npos);
}

TEST_CASE("executor: an approved ask-mode call covers files the rules treat alike",
          "[tools_search][permissions][integration]") {
    // The call's own mode is ask (grep's default: ask) and the user approved it:
    // files whose mode is also plain ask are covered by that approval. A rule
    // STRICTER than the call (a deny) withholds, and so does an ask pattern:
    // it demands a prompt for that file by name, which approving the tree
    // was not -- though both resolve to ask.
    RulesFixture f;
    testing::AlwaysAllowPermissionChecker checker;
    const auto policy = f.Policy("ask");
    tools::ToolExecutor executor(f.registry, checker, policy, tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto text = TextOf(executor.Run("t1", "grep", {{"pattern", "needle"}}, ctx));
    CHECK(checker.seen.size() == 1);
    CHECK(text.find("a.txt") != std::string::npos);
    CHECK(text.find("confidential/plan.txt") == std::string::npos);
    CHECK(text.find("secrets/key.txt") == std::string::npos);
    CHECK(text.find(".env") == std::string::npos);

    // Rooted at the file itself the call was asked about it by name.
    const auto named = TextOf(executor.Run(
        "t2", "grep", {{"pattern", "needle"}, {"path", "confidential/plan.txt"}}, ctx));
    CHECK(named.find("confidential/plan.txt") != std::string::npos);
}

// --- 2026-12-27 review fixes ---------------------------------------------------

TEST_CASE("grep: a file it cannot open is disclosed, not read as no matches",
          "[tools_search][grep_tool]") {
    // Regression: ScanFile returned on open() failure without counting, so a
    // chmod-000 file holding the only match came back as "No matches found".
    if (::geteuid() == 0) SKIP("root bypasses file permissions");
    Fixture f;
    const auto locked = f.Write("locked.txt", "needle\n");
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"pattern", "needle"}}, ctx);
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    CHECK(result.content_text.rfind("No matches found\n", 0) == 0);
    CHECK(result.content_text.find("1 file(s)/director(ies) could not be read") !=
          std::string::npos);
}

TEST_CASE("grep: CRLF line endings do not defeat `$` or leak a CR",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("dos.txt", "first\r\nTODO\r\nlast\r\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    // grep_files goes through the whole-buffer pre-filter too.
    CHECK(tools_search::MakeGrepFilesTool(f.settings)
              ->execute({{"pattern", "TODO$"}}, ctx)
              .content_text == "dos.txt:1\n");
    const auto content =
        tool->execute({{"pattern", "TODO$"}}, ctx);
    CHECK(content.content_text == "dos.txt:2:TODO\n");
}

TEST_CASE("grep: a long line is cut on a UTF-8 boundary", "[tools_search][grep_tool]") {
    Fixture f;
    f.settings.grep_max_line_length = 4;
    f.Write("u.txt", "abc\xC3\xA9xyz\n");  // "abcé..." -- é straddles byte 4
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    const auto result =
        tool->execute({{"pattern", "abc"}}, ctx);
    CHECK(result.content_text == "u.txt:1:abc [...truncated]\n");
}

TEST_CASE("grep: a configured default over the ceiling is not reported as a clip",
          "[tools_search][grep_tool]") {
    // The model asked for no head_limit, so "head_limit clipped" was false.
    Fixture f;
    f.settings.grep_default_head_limit = 50;
    f.settings.grep_max_results = 10;
    f.Write("a.txt", "hit\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->execute({{"pattern", "hit"}}, ctx).content_text == "a.txt:1:hit\n");
    // A head_limit the model asked past the ceiling still says so.
    CHECK(tool->execute({{"pattern", "hit"}, {"head_limit", 20}}, ctx).content_text.find(
              "(head_limit clipped to the maximum of 10 results)") != std::string::npos);
}

TEST_CASE("grep: the withheld-files footer does not promise a prompt for a deny",
          "[tools_search][grep_tool][permissions]") {
    Fixture f;
    f.Write(".env", "SECRET=alpha\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    ctx.path_permitted = [](const std::filesystem::path&) { return false; };

    const auto result = tool->execute({{"pattern", "SECRET"}}, ctx);
    CHECK(result.content_text.find("to be asked") == std::string::npos);
    CHECK(result.content_text.find("unless a rule refuses it outright") != std::string::npos);
}

TEST_CASE("glob: wildcard patterns that leave the search root are refused too",
          "[tools_search][glob_tool]") {
    // Regression: only the literal fast path checked, so `/etc/*` and
    // `../*.cpp` walked to a confident "No files found".
    Fixture f;
    f.Write("src/main.cpp", "x");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto absolute = tool->execute({{"pattern", "/etc/*"}}, ctx);
    CHECK(absolute.is_error);
    CHECK(absolute.content_text == "pattern must be relative to the search root");
    const auto up = tool->execute({{"pattern", "../*.cpp"}, {"path", "src"}}, ctx);
    CHECK(up.is_error);
    CHECK(up.content_text == "pattern must not traverse out of the search root");
    CHECK(tool->execute({{"pattern", "src/**/../*.cpp"}}, ctx).is_error);
    CHECK_FALSE(tool->execute({{"pattern", "**/*.cpp"}}, ctx).is_error);
}

TEST_CASE("walker: a symlinked .gitignore is not read", "[tools_search][walker][gitignore]") {
    Fixture f;
    f.Write("elsewhere/rules", "*.txt\n");
    f.Write("a.txt", "x");
    std::filesystem::create_symlink(f.dir.path() / "elsewhere" / "rules",
                                    f.dir.path() / ".gitignore");

    std::vector<std::string> rels;
    tools_search::WalkOptions options;
    tools_search::WalkTree(f.dir.path(), options, [&](const tools_search::WalkEntry& e) {
        rels.push_back(e.rel_path);
        return true;
    });
    CHECK(std::find(rels.begin(), rels.end(), "a.txt") != rels.end());
}

TEST_CASE("grep and glob disclose where a search root really resolves",
          "[tools_search][disclosure]") {
    // An outside-workdir approval must name the directory actually walked:
    // the typed `link` alone hides that it is a symlink out of the project.
    Fixture f;
    TempDir outside;
    std::filesystem::create_directory_symlink(outside.path(), f.dir.path() / "link");
    const auto target = std::filesystem::weakly_canonical(outside.path()).string();
    auto grep = tools_search::MakeGrepTool(f.settings);
    auto glob = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();

    const auto g = grep->Disclose({{"pattern", "x"}, {"path", "link"}}, ctx).summary;
    CHECK(g == "grep: x in link (resolves to " + target + ")");
    const auto l = glob->Disclose({{"pattern", "*"}, {"path", "link"}}, ctx).summary;
    CHECK(l == "glob: * in link (resolves to " + target + ")");
    // A plain path inside the project is named as typed.
    f.Write("src/a.txt", "x");
    CHECK(grep->Disclose({{"pattern", "x"}, {"path", "src"}}, ctx).summary == "grep: x in src");
    CHECK(glob->Disclose({{"pattern", "*"}}, ctx).summary == "glob: * in .");
    // A `..` names a place only relative to the project: spelled out too.
    const auto parent = std::filesystem::weakly_canonical(f.dir.path()).parent_path().string();
    CHECK(grep->Disclose({{"pattern", "x"}, {"path", ".."}}, ctx).summary ==
          "grep: x in .. (resolves to " + parent + ")");
}

TEST_CASE("glob: a pattern without `/` matches names at any depth, as grep's glob does",
          "[tools_search][glob_tool]") {
    // gitignore's anchoring in both tools: a model that carried one habit to
    // the other got an empty or partial result.
    Fixture f;
    f.Write("top.md", "x");
    f.Write("docs/deep/inner.md", "x");
    f.Write("docs/README", "x");
    auto glob = tools_search::MakeGlobTool(f.settings);
    auto grep_files = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();

    const auto any_depth = glob->execute({{"pattern", "*.md"}}, ctx);
    CHECK(any_depth.content_text.find("top.md") != std::string::npos);
    CHECK(any_depth.content_text.find("docs/deep/inner.md") != std::string::npos);
    // A literal name too: the basename at any depth.
    CHECK(glob->execute({{"pattern", "inner.md"}}, ctx).content_text == "docs/deep/inner.md\n");

    // With `/`, anchored at the search root; `./` anchors the top level.
    CHECK(glob->execute({{"pattern", "./*.md"}}, ctx).content_text == "top.md\n");
    CHECK(glob->execute({{"pattern", "docs/*.md"}}, ctx).content_text == "No files found");
    CHECK(glob->execute({{"pattern", "docs/**/*.md"}}, ctx).content_text ==
          "docs/deep/inner.md\n");

    // grep's glob reads the same patterns the same way.
    CHECK(grep_files->execute({{"pattern", "x"}, {"glob", "*.md"}}, ctx).content_text ==
          "docs/deep/inner.md:1\ntop.md:1\n");
    CHECK(grep_files->execute({{"pattern", "x"}, {"glob", "./*.md"}}, ctx).content_text ==
          "top.md:1\n");
}

TEST_CASE("a trailing `/` names directories, at any depth, in glob and grep's glob alike",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("src/a.txt", "x");
    f.Write("lib/src/b.txt", "x");
    f.Write("srcfile", "x");
    auto glob = tools_search::MakeGlobTool(f.settings);
    auto grep_files = tools_search::MakeGrepFilesTool(f.settings);
    auto ctx = f.Context();

    // Directories named src, wherever: not anchored by the trailing slash.
    const auto dirs = glob->execute({{"pattern", "src/"}}, ctx).content_text;
    CHECK(dirs.find("lib/src/") != std::string::npos);
    CHECK(dirs.find("srcfile") == std::string::npos);
    CHECK(glob->execute({{"pattern", "*/"}}, ctx).content_text.find("lib/") != std::string::npos);
    // grep's glob takes the files under them.
    CHECK(grep_files->execute({{"pattern", "x"}, {"glob", "src/"}}, ctx).content_text ==
          "lib/src/b.txt:1\nsrc/a.txt:1\n");
    CHECK(grep_files->execute({{"pattern", "x"}, {"glob", "./src/"}}, ctx).content_text ==
          "src/a.txt:1\n");
}

TEST_CASE("grep and grep_files each take one fixed set of fields",
          "[tools_search][grep_tool]") {
    Fixture f;
    const auto grep = tools_search::MakeGrepTool(f.settings);
    const auto files = tools_search::MakeGrepFilesTool(f.settings);
    const auto& lines = grep->spec().definition.input_schema["properties"];
    const auto& listed = files->spec().definition.input_schema["properties"];
    CHECK(grep->spec().name == "grep");
    CHECK(files->spec().name == "grep_files");
    CHECK_FALSE(lines.contains("output_mode"));
    CHECK(lines.contains("context_before"));
    // Context applies to lines only, so grep_files has none to offer.
    CHECK_FALSE(listed.contains("context_before"));
    CHECK_FALSE(listed.contains("context_after"));
    // The full contract is said once; grep_files points at it.
    CHECK(files->spec().definition.description.find("{tool:grep}") != std::string::npos);
}

TEST_CASE("every optional search tool field says what omitting it does", "[tools_search]") {
    Fixture f;
    const std::unique_ptr<tools::Tool> all[] = {tools_search::MakeGrepTool(f.settings),
                                                tools_search::MakeGrepFilesTool(f.settings),
                                                tools_search::MakeGlobTool(f.settings)};
    for (const auto& tool : all) {
        const auto& schema = tool->spec().definition.input_schema;
        for (const auto& [name, field] : schema.at("properties").items()) {
            const auto& required = schema.at("required");
            if (std::any_of(required.begin(), required.end(),
                            [&](const nlohmann::json& r) { return r == name; })) {
                continue;
            }
            std::string text = field.at("description").get<std::string>();
            std::ranges::transform(text, text.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
            INFO(tool->spec().name << "." << name << ": " << text);
            CHECK((text.find("default") != std::string::npos ||
                   text.find("omitted") != std::string::npos));
        }
    }
    // grep's offset counts result lines, not file lines as read's does.
    const auto grep = tools_search::MakeGrepTool(f.settings);
    CHECK_THAT(grep->spec().definition.input_schema["properties"]["offset"]["description"]
                   .get<std::string>(),
               Catch::Matchers::ContainsSubstring("of the result"));
}

// --- pre-1.3 review ----------------------------------------------------------

TEST_CASE("grep: without context, separate matches get no `--` between them",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("code.py", "match\n\n\nmatch\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto lines = f.Lines(tool->execute({{"pattern", "match"}}, ctx));
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "code.py:1:match");
    CHECK(lines[1] == "code.py:4:match");
}

TEST_CASE("grep: a context near INT_MAX reaches the file's ends, never wraps",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.settings.grep_max_context_lines = std::numeric_limits<int>::max();
    f.Write("code.py", "a\nmatch\nb\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto lines = f.Lines(tool->execute({{"pattern", "match"},
                                              {"context_before", std::numeric_limits<int>::max()},
                                              {"context_after", std::numeric_limits<int>::max()}},
                                             ctx));
    REQUIRE(lines.size() == 3);
    CHECK(lines[0] == "code.py-1:a");
    CHECK(lines[1] == "code.py:2:match");
    CHECK(lines[2] == "code.py-3:b");
}

TEST_CASE("grep: one call reads one snapshot of the settings", "[tools_search][grep_tool]") {
    // A reconfigure landing mid-walk must not change the caps the rest of
    // the call applies: here the line cut of the file scanned after it.
    Fixture f;
    f.settings.grep_max_line_length = 5;
    f.Write("code.py", "match and a long tail\n");
    auto live = std::make_shared<common::LiveValue<tools_search::SearchSettings>>(f.settings);
    auto tool = tools_search::MakeGrepTool(live);
    auto ctx = f.Context();
    ctx.path_permitted = [&live](const std::filesystem::path&) {
        auto next = *live->Get();
        next.grep_max_line_length = 1000;
        live->Set(next);
        return true;
    };
    const auto lines = f.Lines(tool->execute({{"pattern", "match"}}, ctx));
    REQUIRE_FALSE(lines.empty());
    CHECK(lines[0] == "code.py:1:match [...truncated]");
}

TEST_CASE("grep: a glob that can never match a walked path is refused, as in glob",
          "[tools_search][grep_tool]") {
    Fixture f;
    f.Write("a.txt", "x\n");
    auto tool = tools_search::MakeGrepTool(f.settings);
    auto ctx = f.Context();
    const auto absolute = tool->execute({{"pattern", "x"}, {"glob", "/etc/*"}}, ctx);
    CHECK(absolute.is_error);
    CHECK(absolute.content_text == "glob must be relative to the search root");
    const auto up = tool->execute({{"pattern", "x"}, {"glob", "../*.txt"}}, ctx);
    CHECK(up.is_error);
    CHECK(up.content_text == "glob must not traverse out of the search root");
}

TEST_CASE("glob translation: a `**` after an escape or brace stays in its segment; POSIX "
          "classes",
          "[tools_search][glob]") {
    const auto escaped = tools_search::GlobToRegex("a\\}**", GlobFlags::kBraceAlternation);
    REQUIRE(escaped);
    CHECK(Matches(*escaped, "a}x"));
    CHECK_FALSE(Matches(*escaped, "a}x/y"));
    const auto braced = tools_search::GlobToRegex("{a,b}**", GlobFlags::kBraceAlternation);
    REQUIRE(braced);
    CHECK(Matches(*braced, "ax"));
    CHECK_FALSE(Matches(*braced, "ax/y"));
    // The three real placements keep their meaning.
    const auto tail = tools_search::GlobToRegex("{a,b}/**", GlobFlags::kBraceAlternation);
    REQUIRE(tail);
    CHECK(Matches(*tail, "a/x/y"));

    const auto posix = tools_search::GlobToRegex("[[:digit:]]x", GlobFlags::kNone);
    REQUIRE(posix);
    CHECK(Matches(*posix, "7x"));
    CHECK_FALSE(Matches(*posix, "ax"));
    CHECK_FALSE(Matches(*posix, "dx"));
    const auto negated = tools_search::GlobToRegex("[![:digit:]]x", GlobFlags::kNone);
    REQUIRE(negated);
    CHECK(Matches(*negated, "ax"));
    CHECK_FALSE(Matches(*negated, "7x"));
    CHECK_FALSE(Matches(*negated, "/x"));
    // A `[:` that opens no POSIX class is two members, and the class still
    // ends at its own `]` -- not at a `:]` further on.
    const auto literal = tools_search::GlobToRegex("[[:]x", GlobFlags::kNone);
    REQUIRE(literal);
    CHECK(Matches(*literal, ":x"));
    CHECK(Matches(*literal, "[x"));
    const auto later = tools_search::GlobToRegex("[[:]a:]", GlobFlags::kNone);
    REQUIRE(later);
    CHECK(Matches(*later, "[a:]"));
}

TEST_CASE("glob: a partial walk states its total as `at least`, even with every match shown",
          "[tools_search][glob_tool]") {
    Fixture f;
    f.Write("a.txt", "");
    f.Write("b.txt", "");
    auto tool = tools_search::MakeGlobTool(f.settings);
    auto ctx = f.Context();
    // Cancelled right after the first match: one kept, one total, partial.
    bool cancel = false;
    ctx.path_permitted = [&cancel](const std::filesystem::path&) {
        cancel = true;
        return true;
    };
    ctx.is_cancelled = [&cancel] { return cancel; };
    const auto result = tool->execute({{"pattern", "*.txt"}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("(at least 1 total; showing newest 1.") != std::string::npos);
    CHECK(result.content_text.find("raise head_limit") == std::string::npos);
    CHECK(result.content_text.find("(stopped early: cancelled)") != std::string::npos);
}

TEST_CASE("case_insensitive says what it does", "[tools_search][grep_tool]") {
    Fixture f;
    const auto files = tools_search::MakeGrepFilesTool(f.settings);
    const auto& spec = files->spec().definition;
    CHECK(spec.input_schema["properties"]["case_insensitive"]["description"]
              .get<std::string>()
              .find("Ignore case") != std::string::npos);
}
