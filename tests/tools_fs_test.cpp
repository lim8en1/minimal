#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <memory>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "estimate_counter.hpp"
#include "minimal/tools/arguments.hpp"
#include "file_editor.hpp"
#include "fs_settings.hpp"
#include "fakes.hpp"
#include "fs_tools.hpp"
#include "line_diff.hpp"
#include "policy.hpp"
#include "tools-fs/permission.hpp"
#include "minimal/tools/permission_spec.hpp"
#include "minimal/agent/context_compactor.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;

namespace {

struct Fixture {
    TempDir dir;
    tools_fs::FsSettings settings;

    tools::ToolContext Context() {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = dir.path();
        return ctx;
    }

    std::filesystem::path Write(const std::string& name, const std::string& content) {
        const auto path = dir.path() / name;
        std::ofstream out(path, std::ios::binary);
        out << content;
        return path;
    }

    std::string Read(const std::string& name) {
        std::ifstream in(dir.path() / name, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        return buffer.str();
    }
};

}  // namespace

// --- read --------------------------------------------------------------------

TEST_CASE("read, write and edit rows summarize as the path typed",
          "[tools_fs][tool_summary]") {
    Fixture f;
    CHECK(tools_fs::MakeReadTool(f.settings)->Summary({{"path", "a.txt"}, {"offset", 40}}) ==
          "a.txt from line 40");
    CHECK(tools_fs::MakeWriteTool(f.settings)->Summary({{"path", "notes/todo.md"}, {"content", "x"}}) ==
          "notes/todo.md");
    CHECK(tools_fs::MakeEditTool(f.settings)->Summary({{"path", "b.cpp"}}) == "b.cpp");
}

TEST_CASE("read renders numbered lines", "[tools_fs][read]") {
    Fixture f;
    f.Write("a.txt", "alpha\nbeta\n");
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "a.txt"}}, ctx);

    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("1\talpha") != std::string::npos);
    CHECK(result.content_text.find("2\tbeta") != std::string::npos);
}

TEST_CASE("read's footer states the total and the next offset", "[tools_fs][read]") {
    // The model has no structured channel -- if the affordance to page isn't in
    // the text, it cannot ask for the rest.
    Fixture f;
    std::string content;
    for (int i = 1; i <= 50; ++i) content += "line" + std::to_string(i) + "\n";
    f.Write("big.txt", content);
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "big.txt"}, {"limit", 10}}, ctx);

    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("of 50") != std::string::npos);
    CHECK(result.content_text.find("offset=11") != std::string::npos);
}

TEST_CASE("read stops at its byte budget on a whole line and says how to continue",
          "[tools_fs][read]") {
    // 2000 lines of 2000 characters is ~4 MB: the line limits alone let one
    // read flood the context.
    Fixture f;
    f.settings.read_max_bytes = 1000;
    std::string content;
    for (int i = 1; i <= 100; ++i) content += std::string(90, 'a') + std::to_string(i) + "\n";
    f.Write("wide.txt", content);
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "wide.txt"}}, ctx);

    CHECK_FALSE(result.is_error);
    // One footer: why the window ended, and the call that continues. Never
    // advice to change `limit` (a smaller one re-reads the same start), and
    // no config words.
    const auto& text = result.content_text;
    const auto footer = text.find("\n[Lines 1\u2013");
    REQUIRE(footer != std::string::npos);
    CHECK(text.find("\n[", footer + 1) == std::string::npos);
    CHECK(text.find("of 100; this read stopped at its size limit. Continue with offset=") !=
          std::string::npos);
    CHECK(text.find("limit,") == std::string::npos);
    CHECK(text.find("smaller") == std::string::npos);
    CHECK(text.find("budget") == std::string::npos);
    CHECK(text.find("configured") == std::string::npos);
    // The offset is the line right after the window's last.
    const auto at = text.find("offset=", footer);
    const int next = std::stoi(text.substr(at + 7));
    CHECK(text.find("\n" + std::to_string(next - 1) + "\t") != std::string::npos);
    CHECK(text.find("\n" + std::to_string(next) + "\t") == std::string::npos);
    CHECK(result.content_text.find("\t" + std::string(90, 'a') + "100") == std::string::npos);
    CHECK(result.content_text.size() < 1000 + 200);

    // One line wider than the whole budget still comes back: paging must
    // always make progress.
    f.settings.read_max_bytes = 10;
    auto narrow = tools_fs::MakeReadTool(f.settings);
    const auto one = narrow->execute({{"path", "wide.txt"}}, ctx);
    CHECK(one.content_text.find("1\t" + std::string(90, 'a') + "1\n") == 0);
    CHECK(one.content_text.find("offset=2") != std::string::npos);
}

TEST_CASE("read reports a missing file as an error result", "[tools_fs][read]") {
    Fixture f;
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "nope.txt"}}, ctx);
    CHECK(result.is_error);
}

TEST_CASE("read declares its path so the executor can classify it",
          "[tools_fs][confinement]") {
    Fixture f;
    auto tool = tools_fs::MakeReadTool(f.settings);

    CHECK(tool->path_confinement_supported());
    CHECK(tool->ExtractPath({{"path", "a.txt"}}) == std::optional<std::string>{"a.txt"});
    CHECK(tool->ExtractPath({{"nope", 1}}) == std::nullopt);
}

// --- write -------------------------------------------------------------------

TEST_CASE("write creates and overwrites", "[tools_fs][write]") {
    Fixture f;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();

    CHECK_FALSE(tool->execute({{"path", "out.txt"}, {"content", "first"}}, ctx).is_error);
    CHECK(f.Read("out.txt") == "first");

    CHECK_FALSE(tool->execute({{"path", "out.txt"}, {"content", "second"}}, ctx).is_error);
    CHECK(f.Read("out.txt") == "second");
}

TEST_CASE("write creates missing parent directories", "[tools_fs][write]") {
    Fixture f;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "sub/dir/out.txt"}, {"content", "x"}}, ctx);

    CHECK_FALSE(result.is_error);
    CHECK(f.Read("sub/dir/out.txt") == "x");
}

// --- edit --------------------------------------------------------------------

namespace {

nlohmann::json EditCall(const char* path, std::string old_str, std::string new_str) {
    return {{"path", path}, {"old_str", std::move(old_str)}, {"new_str", std::move(new_str)}};
}

}  // namespace

TEST_CASE("edit is one operation: every field it needs is required, nothing else accepted",
          "[tools_fs][edit][invariant]") {
    // The overloaded edit (view/create/str_replace/insert behind `command`)
    // could require only command and path; under constrained decoding a model
    // legally omitted new_str and looped. One operation, one fixed schema.
    Fixture f;
    const auto edit = tools_fs::MakeEditTool(f.settings);
    const auto& schema = edit->spec().definition.input_schema;
    CHECK(schema.at("required") == nlohmann::json::array({"path", "old_str", "new_str"}));
    CHECK(schema.at("additionalProperties") == false);
    CHECK(schema.at("properties").size() == 4);
    CHECK(schema.at("properties").at("replace_all").at("type") == "boolean");
    CHECK_FALSE(schema.at("properties").contains("command"));
    // read and write are fixed-shape too.
    for (const auto& tool : {tools_fs::MakeReadTool(f.settings), tools_fs::MakeWriteTool(f.settings)}) {
        INFO(tool->spec().name);
        CHECK(tool->spec().definition.input_schema.at("additionalProperties") == false);
    }
}

TEST_CASE("write over the byte cap does not steer the model to a shell", "[tools_fs][write]") {
    // bash would land the same bytes without write's permission prompt and diff.
    Fixture f;
    f.settings.edit_max_editable_file_bytes = 16;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "big.txt"}, {"content", std::string(100, 'z')}}, ctx);
    REQUIRE(result.is_error);
    CHECK(result.content_text.find("16-byte limit") != std::string::npos);
    CHECK(result.content_text.find("shell") == std::string::npos);
}

TEST_CASE("edit requires exactly one match unless replace_all", "[tools_fs][edit][invariant]") {
    Fixture f;
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    SECTION("exactly one succeeds") {
        f.Write("a.txt", "alpha\nbeta\n");
        const auto result = tool->execute(EditCall("a.txt", "beta", "GAMMA"), ctx);
        CHECK_FALSE(result.is_error);
        CHECK(result.content_text == "Replaced 1 occurrence in a.txt");
        CHECK(f.Read("a.txt") == "alpha\nGAMMA\n");
    }

    SECTION("zero matches fails and leaves the file alone") {
        f.Write("a.txt", "alpha\n");
        const auto result = tool->execute(EditCall("a.txt", "nope", "x"), ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("not found") != std::string::npos);
        CHECK(f.Read("a.txt") == "alpha\n");
    }

    SECTION("multiple matches fails without modifying anything, and names both ways out") {
        // The case that matters: silently replacing the first of several would
        // edit a line the caller never looked at, and the corruption is nearly
        // invisible in review.
        f.Write("a.txt", "x = 1\ny = 1\n");
        const auto result = tool->execute(EditCall("a.txt", "= 1", "= 2"), ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("appears 2 times") != std::string::npos);
        CHECK(result.content_text.find("more surrounding text") != std::string::npos);
        CHECK(result.content_text.find("replace_all") != std::string::npos);
        CHECK(f.Read("a.txt") == "x = 1\ny = 1\n");
    }

    SECTION("overlapping matches also fail, not just adjacent ones") {
        // Regression: counting by skipping needle.size() bytes past each hit
        // missed OVERLAPPING occurrences -- "aa" in "aaa" is at offsets 0 and
        // 1, but skipping to offset 2 only ever saw the first, so the
        // uniqueness check passed and replaced a location the caller never
        // uniquely identified.
        f.Write("a.txt", "aaa\n");
        const auto result = tool->execute(EditCall("a.txt", "aa", "Z"), ctx);
        CHECK(result.is_error);
        CHECK(f.Read("a.txt") == "aaa\n");
        // The remedy says what replace_all would really do: the two overlapping
        // matches are one replacement, not "every occurrence".
        CHECK_THAT(result.content_text,
                   Catch::Matchers::ContainsSubstring("appears 2 times in") &&
                       Catch::Matchers::ContainsSubstring(
                           ", overlapping; include more surrounding text so it matches once, "
                           "or set replace_all to replace 1 occurrence, left to right"));
    }

    SECTION("an empty old_str is refused") {
        f.Write("a.txt", "alpha\n");
        const auto result = tool->execute(EditCall("a.txt", "", "x"), ctx);
        CHECK(result.is_error);
        CHECK(result.content_text.find("must not be empty") != std::string::npos);
        CHECK(f.Read("a.txt") == "alpha\n");
    }

    SECTION("a missing file is an error, not a create") {
        const auto result = tool->execute(EditCall("new.txt", "a", "b"), ctx);
        CHECK(result.is_error);
        CHECK_FALSE(std::filesystem::exists(f.dir.path() / "new.txt"));
    }
}

TEST_CASE("edit replace_all replaces every occurrence, left to right", "[tools_fs][edit]") {
    Fixture f;
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    f.Write("a.txt", "x = 1\ny = 1\nz = 1\n");
    auto call = EditCall("a.txt", "= 1", "= 2");
    call["replace_all"] = true;
    const auto result = tool->execute(call, ctx);
    REQUIRE_FALSE(result.is_error);
    CHECK(result.content_text == "Replaced 3 occurrences in a.txt");
    CHECK(f.Read("a.txt") == "x = 2\ny = 2\nz = 2\n");

    // A replacement is never matched again, and an overlap is replaced once,
    // where it starts.
    f.Write("b.txt", "aaa a");
    auto overlap = EditCall("b.txt", "a", "aa");
    overlap["replace_all"] = true;
    REQUIRE_FALSE(tool->execute(overlap, ctx).is_error);
    CHECK(f.Read("b.txt") == "aaaaaa aa");
    f.Write("c.txt", "aaa");
    auto pair = EditCall("c.txt", "aa", "Z");
    pair["replace_all"] = true;
    const auto paired = tool->execute(pair, ctx);
    REQUIRE_FALSE(paired.is_error);
    CHECK(f.Read("c.txt") == "Za");
    // The count reported is the count replaced, and the count the refusal
    // without replace_all promised: "aa" sits at 3 places in "aaaa", 2 of
    // them apart.
    CHECK(paired.content_text == "Replaced 1 occurrence in c.txt");
    f.Write("e.txt", "aaaa");
    const auto refused = tool->execute(EditCall("e.txt", "aa", "Z"), ctx);
    CHECK_THAT(refused.content_text,
               Catch::Matchers::ContainsSubstring("appears 3 times") &&
                   Catch::Matchers::ContainsSubstring("replace 2 occurrences, left to right"));
    auto quad = EditCall("e.txt", "aa", "Z");
    quad["replace_all"] = true;
    CHECK(tool->execute(quad, ctx).content_text == "Replaced 2 occurrences in e.txt");
    CHECK(f.Read("e.txt") == "ZZ");

    // replace_all false is the default's exactly-once rule.
    f.Write("d.txt", "q q");
    auto once = EditCall("d.txt", "q", "r");
    once["replace_all"] = false;
    CHECK(tool->execute(once, ctx).is_error);
    CHECK(f.Read("d.txt") == "q q");
}

TEST_CASE("an insert is an edit anchored on the neighbouring line", "[tools_fs][edit]") {
    // The description's recipe for what the insert command used to do --
    // the only place a model learns it, so the recipe and the delete spelling
    // must stay in what it is shown.
    Fixture f;
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();
    const auto& definition = tool->spec().definition;
    CHECK_THAT(definition.description,
               Catch::Matchers::ContainsSubstring("To insert, set old_str to the line(s) beside "
                                                  "the insertion point and repeat them in "
                                                  "new_str with the new lines"));
    CHECK_THAT(definition.input_schema.at("properties").at("new_str").at("description").get<std::string>(),
               Catch::Matchers::ContainsSubstring("\"\" deletes old_str"));

    f.Write("a.txt", "one\nthree\n");
    REQUIRE_FALSE(tool->execute(EditCall("a.txt", "one\n", "one\ntwo\n"), ctx).is_error);
    CHECK(f.Read("a.txt") == "one\ntwo\nthree\n");

    // A file with no trailing newline keeps having none: only the named bytes
    // change.
    f.Write("b.txt", "one\ntwo");
    REQUIRE_FALSE(tool->execute(EditCall("b.txt", "two", "two\nthree"), ctx).is_error);
    CHECK(f.Read("b.txt") == "one\ntwo\nthree");
}

TEST_CASE("argument errors name every unknown, missing and mistyped field at once",
          "[tools_fs][arguments]") {
    // The case seen live: a weak model sent the old str_replace shape with a
    // stray view_range and no new_str, meaning to delete. The error must name
    // the stray field, the missing one and how a deletion is spelled -- in one
    // message, so one retry can fix all of it.
    Fixture f;
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();
    f.Write("a.txt", "keep\ndrop\n");

    const auto mixed = tool->execute(
        {{"path", "a.txt"}, {"old_str", "drop\n"}, {"view_range", {1, 2}}}, ctx);
    CHECK(mixed.is_error);
    CHECK(mixed.content_text ==
          "`view_range` is not a field of edit; `new_str` is missing (use \"\" to delete old_str). "
          "edit takes path, old_str, new_str; optional: replace_all");
    CHECK(f.Read("a.txt") == "keep\ndrop\n");

    // The old command field is unknown, not ignored.
    const auto command = tool->execute(
        {{"command", "str_replace"}, {"path", "a.txt"}, {"old_str", "drop\n"}, {"new_str", ""}}, ctx);
    CHECK(command.is_error);
    CHECK(command.content_text.find("`command` is not a field of edit") != std::string::npos);
    CHECK(f.Read("a.txt") == "keep\ndrop\n");

    // A wrong type names the type received; it is not reported as missing.
    const auto wrong_type = tool->execute(
        {{"path", "a.txt"}, {"old_str", "drop\n"}, {"new_str", 0}, {"replace_all", "yes"}}, ctx);
    CHECK(wrong_type.is_error);
    CHECK(wrong_type.content_text ==
          "`new_str` must be a string, got integer; `replace_all` must be a boolean, got string");

    // Following the hint works.
    const auto deleted = tool->execute(EditCall("a.txt", "drop\n", ""), ctx);
    CHECK_FALSE(deleted.is_error);
    CHECK(f.Read("a.txt") == "keep\n");
}

TEST_CASE("read and write name their argument errors the same way", "[tools_fs][arguments]") {
    Fixture f;
    f.Write("a.txt", "x\n");
    auto ctx = f.Context();
    auto read = tools_fs::MakeReadTool(f.settings);
    auto write = tools_fs::MakeWriteTool(f.settings);

    // The old edit view's field on read: named, with read's own fields.
    const auto ranged = read->execute({{"path", "a.txt"}, {"view_range", {1, 2}}}, ctx);
    CHECK(ranged.is_error);
    CHECK(ranged.content_text ==
          "`view_range` is not a field of read. read takes path; optional: limit, offset");

    const auto typed = read->execute({{"path", "a.txt"}, {"offset", "1"}, {"limit", 1.5}}, ctx);
    CHECK(typed.is_error);
    CHECK(typed.content_text.find("`offset` must be an integer, got string") != std::string::npos);
    CHECK(typed.content_text.find("`limit` must be an integer, got number") != std::string::npos);

    CHECK(read->execute(nlohmann::json(), ctx).content_text.find("`path` is missing") !=
          std::string::npos);
    CHECK(read->execute(nlohmann::json::object(), ctx).content_text.find("`path` is missing") !=
          std::string::npos);
    CHECK(read->execute({{"path", 7}}, ctx).content_text ==
          "`path` must be a string, got integer");
    CHECK(read->execute(nlohmann::json::array(), ctx).content_text ==
          "the arguments of read must be a JSON object, got array");

    // The old edit create's field on write.
    const auto created = write->execute({{"path", "n.txt"}, {"file_text", "x"}}, ctx);
    CHECK(created.is_error);
    CHECK(created.content_text ==
          "`file_text` is not a field of write; `content` is missing. write takes path, content");
    CHECK_FALSE(std::filesystem::exists(f.dir.path() / "n.txt"));
}

TEST_CASE("argument checking follows JSON Schema on integers and closed objects",
          "[tools_fs][arguments]") {
    const nlohmann::json closed = {
        {"type", "object"},
        {"properties", {{"n", {{"type", "integer"}}}, {"s", {{"type", "string"}}}}},
        {"required", nlohmann::json::array({"s"})},
        {"additionalProperties", false}};
    // An integer is a number with no fractional part, however it is spelled.
    CHECK(tools::CheckArguments("t", closed, {{"s", "x"}, {"n", 3.0}}).empty());
    CHECK(tools::CheckArguments("t", closed, {{"s", "x"}, {"n", 3.5}}) ==
          "`n` must be an integer, got number");
    CHECK(tools::CheckArguments("t", closed, {{"s", 2.0}}) ==
          "`s` must be a string, got integer");

    // Unknown fields are refused only when the schema closes the object.
    nlohmann::json open = closed;
    open.erase("additionalProperties");
    CHECK(tools::CheckArguments("t", open, {{"s", "x"}, {"extra", 1}}).empty());
    CHECK(tools::CheckArguments("t", closed, {{"s", "x"}, {"extra", 1}}) ==
          "`extra` is not a field of t. t takes s; optional: n");
}

TEST_CASE("argument errors stay coherent over an untidy schema", "[tools_fs][arguments]") {
    // A required name missing from `properties` is still a field: never
    // "not a field" and "takes it" in one message.
    const nlohmann::json undeclared = {
        {"type", "object"},
        {"properties", {{"a", {{"type", "string"}}}}},
        {"required", nlohmann::json::array({"a", "b"})},
        {"additionalProperties", false}};
    CHECK(tools::CheckArguments("t", undeclared, {{"a", "x"}, {"b", "y"}}).empty());
    CHECK(tools::CheckArguments("t", undeclared, {{"a", "x"}}) ==
          "`b` is missing. t takes a, b");

    // A name listed twice in `required` is one field.
    const nlohmann::json repeated = {
        {"type", "object"},
        {"properties", {{"a", {{"type", "string"}}}}},
        {"required", nlohmann::json::array({"a", "a"})},
        {"additionalProperties", false}};
    CHECK(tools::CheckArguments("t", repeated, nlohmann::json::object()) ==
          "`a` is missing. t takes a");

    // With nothing required, the field list does not read as required.
    const nlohmann::json optional_only = {
        {"type", "object"},
        {"properties", {{"a", {{"type", "string"}}}, {"b", {{"type", "string"}}}}},
        {"additionalProperties", false}};
    CHECK(tools::CheckArguments("t", optional_only, {{"c", 1}}) ==
          "`c` is not a field of t. t's fields are all optional: a, b");
}

TEST_CASE("an integer argument past int64 saturates, never wraps", "[tools_fs][arguments]") {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    CHECK(tools::IntegerArgument(nlohmann::json(7)) == 7);
    CHECK(tools::IntegerArgument(nlohmann::json(-7)) == -7);
    CHECK(tools::IntegerArgument(nlohmann::json(7.0)) == 7);
    CHECK(tools::IntegerArgument(nlohmann::json(std::numeric_limits<std::uint64_t>::max())) ==
          kMax);
    CHECK(tools::IntegerArgument(nlohmann::json(1e300)) == kMax);
    CHECK(tools::IntegerArgument(nlohmann::json(-1e300)) == kMin);

    // Through read: a huge limit is the ceiling, as the description says; a
    // huge offset and a negative limit are refused, by name.
    Fixture f;
    f.settings.read_max_lines = 2;
    f.Write("a.txt", "one\ntwo\nthree\n");
    auto read = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();
    for (const nlohmann::json& limit :
         {nlohmann::json(std::numeric_limits<std::uint64_t>::max()), nlohmann::json(1e300),
          nlohmann::json(5000000000)}) {
        INFO(limit.dump());
        const auto result = read->execute({{"path", "a.txt"}, {"limit", limit}}, ctx);
        CHECK_FALSE(result.is_error);
        CHECK_THAT(result.content_text,
                   Catch::Matchers::ContainsSubstring("lines per read"));
    }
    const auto two = read->execute({{"path", "a.txt"}, {"limit", 1.0}, {"offset", 2.0}}, ctx);
    CHECK_FALSE(two.is_error);
    CHECK_THAT(two.content_text, Catch::Matchers::ContainsSubstring("2\ttwo"));
    CHECK_THAT(read->execute({{"path", "a.txt"}, {"offset", std::numeric_limits<std::uint64_t>::max()}},
                             ctx)
                   .content_text,
               Catch::Matchers::StartsWith("offset must be a line number"));
    CHECK(read->execute({{"path", "a.txt"}, {"limit", -1}}, ctx).content_text ==
          "limit must not be negative");
}

TEST_CASE("the fs tool definitions cost no more tokens than the overloaded edit did",
          "[tools_fs][budget]") {
    // What the model receives per request: name, description and input
    // schema, with {tool:...} references rendered -- the estimate token
    // counter's byte measure, at its default 4 bytes a token. Before the split (read, write,
    // and edit with view/create/str_replace/insert) it was 3356 bytes, 839
    // tokens. The split must not cost more than the tool it replaced.
    constexpr std::int64_t kBeforeSplitTokens = 839;
    Fixture f;
    tools::ToolRegistry registry;
    registry.Register(tools_fs::MakeReadTool(f.settings));
    registry.Register(tools_fs::MakeWriteTool(f.settings));
    registry.Register(tools_fs::MakeEditTool(f.settings));
    auto definitions = registry.DefinitionsFor({"read", "write", "edit"});
    REQUIRE(definitions.size() == 3);
    registry.ResolveToolReferences(definitions);
    for (const auto& definition : definitions) {
        INFO(definition.description);
        CHECK(definition.description.find("{tool:") == std::string::npos);
    }
    const std::int64_t bytes = tokens_estimate::EstimateBytes(std::nullopt, definitions, {});
    const std::int64_t tokens = bytes / tokens_estimate::kDefaultBytesPerToken;
    INFO("bytes " << bytes << ", tokens " << tokens);
    CHECK(tokens <= kBeforeSplitTokens);
}

TEST_CASE("read's description quotes the truncation markers read emits", "[tools_fs][read]") {
    Fixture f;
    const auto tool = tools_fs::MakeReadTool(f.settings);
    const std::string& description = tool->spec().definition.description;
    CHECK(description.find("`" + tools::LineTruncatedMarker() + "`") != std::string::npos);
    CHECK(description.find("`" + tools::NulTruncatedMarker() + "`") != std::string::npos);
}

// A model that called read without offset, got lines 1-N and decided the tool
// had "ignored offset": every optional field says what leaving it out does.
TEST_CASE("every optional fs tool field says what omitting it does", "[tools_fs]") {
    Fixture f;
    const std::unique_ptr<tools::Tool> all[] = {tools_fs::MakeReadTool(f.settings),
                                                tools_fs::MakeWriteTool(f.settings),
                                                tools_fs::MakeEditTool(f.settings)};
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
    const auto read = tools_fs::MakeReadTool(f.settings);
    CHECK_THAT(read->spec().definition.input_schema["properties"]["offset"]["description"]
                   .get<std::string>(),
               Catch::Matchers::ContainsSubstring("Omitted: line 1."));
}

TEST_CASE("write and edit are not parallel-safe", "[tools_fs][invariant]") {
    // Regression: both default(true)d, though each is a read-modify-write of
    // the whole file with no lock -- two calls against the same path in one
    // turn race, and whichever atomic rename lands second silently discards
    // the other's change while both report success.
    Fixture f;
    CHECK_FALSE(tools_fs::MakeWriteTool(f.settings)->parallel_safe());
    CHECK_FALSE(tools_fs::MakeEditTool(f.settings)->parallel_safe());
}

TEST_CASE("edit refuses a file over the byte cap", "[tools_fs][edit]") {
    // An edit must hold the whole file to rewrite it, unlike read which
    // streams a window -- hence a bound.
    Fixture f;
    f.settings.edit_max_editable_file_bytes = 16;
    f.Write("big.txt", std::string(100, 'x'));
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(EditCall("big.txt", "x", "y"), ctx);

    CHECK(result.is_error);
    CHECK(result.content_text.find("limit") != std::string::npos);
}

TEST_CASE("edit refuses when the REPLACEMENT would push the file over the cap",
         "[tools_fs][edit]") {
    // The existing-file cap above bounds LoadWholeFile's input; new_str is
    // model-controlled and unbounded on its own. A small file plus a huge
    // new_str used to sail through -- the ceiling only checked what was
    // already on disk, not what execute() was about to write.
    Fixture f;
    f.settings.edit_max_editable_file_bytes = 16;
    f.Write("small.txt", "x");
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(EditCall("small.txt", "x", std::string(100, 'y')), ctx);

    CHECK(result.is_error);
    CHECK(result.content_text.find("limit") != std::string::npos);
    CHECK(f.Read("small.txt") == "x");  // rejected before the write, not after
}

TEST_CASE("edit replace_all is refused from the projected size, before the result is built",
          "[tools_fs][edit]") {
    // Every short match times a large new_str: the result used to be built in
    // full and only then measured, so an over-cap call allocated
    // occurrences x new_str bytes before being refused. The size is now
    // projected from the match count: 4096 matches x 4096 bytes.
    Fixture f;
    f.settings.edit_max_editable_file_bytes = 64 * 1024;
    f.Write("a.txt", std::string(4096, 'a'));
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    auto call = EditCall("a.txt", "a", std::string(4096, 'b'));
    call["replace_all"] = true;
    const auto result = tool->execute(call, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text ==
          "the edit would produce a file of 16777216 bytes, over the 65536 byte edit limit -- "
          "use a different approach for files this large");
    CHECK(f.Read("a.txt") == std::string(4096, 'a'));

    // Exactly at the cap is within it: 16 matches of 1 byte become 16 x 4.
    f.settings.edit_max_editable_file_bytes = 64;
    auto at_cap = tools_fs::MakeEditTool(f.settings);
    f.Write("b.txt", std::string(16, 'a'));
    auto fits = EditCall("b.txt", "a", "bbbb");
    fits["replace_all"] = true;
    CHECK(at_cap->execute(fits, ctx).content_text == "Replaced 16 occurrences in b.txt");
    CHECK(f.Read("b.txt") == std::string(64, 'b'));
    f.Write("c.txt", std::string(16, 'a'));
    auto over = EditCall("c.txt", "a", "bbbbb");
    over["replace_all"] = true;
    CHECK_THAT(at_cap->execute(over, ctx).content_text,
               Catch::Matchers::StartsWith("the edit would produce a file of 80 bytes"));
}

TEST_CASE("write over the byte cap leaves no directory debris",
         "[tools_fs][write][invariant]") {
    // Regression: CreateParents ran BEFORE the size check, so a rejected
    // write with a nested path still left the empty parent directories
    // behind it.
    Fixture f;
    f.settings.edit_max_editable_file_bytes = 16;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(
        {{"path", "new/deep/dir/file.txt"}, {"content", std::string(100, 'z')}}, ctx);

    CHECK(result.is_error);
    CHECK_FALSE(std::filesystem::exists(f.dir.path() / "new"));
}

// --- permission disclosure ----------------------------------------------------
//
// Regression: the base Tool::Disclose default names only the TOOL
// ("read"/"write"/"edit"), never the file -- so the permission modal asked
// the user to authorize a filesystem operation without saying which file,
// though the very next transcript row (post-approval) named it. Each of
// these asserts the disclosed summary names the path, and (write/edit) says
// what will happen to it.

TEST_CASE("read discloses the path", "[tools_fs][read][disclosure]") {
    Fixture f;
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({{"path", "src/main.cpp"}}, ctx);
    CHECK(disclosure.summary.find("src/main.cpp") != std::string::npos);
    CHECK(disclosure.complete);
}

TEST_CASE("read's disclosure is incomplete when the path is missing", "[tools_fs][read][disclosure]") {
    Fixture f;
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({}, ctx);
    CHECK_FALSE(disclosure.complete);
}

TEST_CASE("write discloses the path, its size, and whether it creates or overwrites",
          "[tools_fs][write][disclosure]") {
    Fixture f;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose({{"path", "out.txt"}, {"content", "hello"}}, ctx);
    CHECK(disclosure.summary.find("out.txt") != std::string::npos);
    CHECK(disclosure.summary.find("creates this file") != std::string::npos);
    CHECK(disclosure.summary.find("5 bytes") != std::string::npos);

    // write replaces an existing file whole: the prompt says so, never
    // "creates" -- the operator would approve a new file and lose an old one.
    f.Write("old.txt", "keep me");
    const auto existing = tool->Disclose({{"path", "old.txt"}, {"content", "x"}}, ctx);
    CHECK(existing.summary.find("overwrites this file") != std::string::npos);
    CHECK(existing.summary.find("creates") == std::string::npos);
}

TEST_CASE("edit discloses the path and what it replaces", "[tools_fs][edit][disclosure]") {
    Fixture f;
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();
    const auto disclosure = tool->Disclose(EditCall("a.txt", "x", "y"), ctx);
    CHECK(disclosure.summary == "edit: a.txt -- replaces text in this file");
    CHECK(disclosure.complete);

    auto all = EditCall("a.txt", "x", "y");
    all["replace_all"] = true;
    CHECK(tool->Disclose(all, ctx).summary ==
          "edit: a.txt -- replaces every occurrence of text in this file");

    CHECK_FALSE(tool->Disclose({{"old_str", "x"}}, ctx).complete);
}

TEST_CASE("write and edit preview the change for the permission prompt",
          "[tools_fs][disclosure][preview]") {
    Fixture f;
    auto write = tools_fs::MakeWriteTool(f.settings);
    auto edit = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    CHECK(write->Disclose({{"path", "a.txt"}, {"content", "one\n  two\n"}}, ctx).preview ==
          "+ one\n+   two\n");
    CHECK(edit->Disclose(EditCall("a.txt", "x = 1", "x = 2\ny = 3"), ctx).preview ==
          "- x = 1\n+ x = 2\n+ y = 3\n");
    // A deletion previews only what goes.
    CHECK(edit->Disclose(EditCall("a.txt", "gone\n", ""), ctx).preview == "- gone\n");

    // A long file is cut to the cap and says how much it left out.
    std::string big;
    for (std::size_t i = 0; i < tools_fs::kPermissionPreviewMaxLines + 5; ++i) big += "l\n";
    const auto preview = write->Disclose({{"path", "a.txt"}, {"content", big}}, ctx).preview;
    CHECK(std::count(preview.begin(), preview.end(), '\n') ==
          static_cast<std::ptrdiff_t>(tools_fs::kPermissionPreviewMaxLines + 1));
    CHECK(preview.find("… 5 more lines") != std::string::npos);
}

TEST_CASE("write and edit offer one project-wide edit grant, never outside or into .git",
          "[tools_fs][disclosure][grants]") {
    Fixture f;
    auto write = tools_fs::MakeWriteTool(f.settings);
    auto edit = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto inside = write->Disclose({{"path", "src/a.txt"}, {"content", "x"}}, ctx);
    REQUIRE(inside.grants.size() == 1);
    CHECK(inside.grants[0].key.rfind("file_write:", 0) == 0);
    CHECK(inside.grants[0].label.find("any file in") != std::string::npos);
    // Same key from edit: one grant covers both tools.
    const auto edited = edit->Disclose(EditCall("b.txt", "x", "y"), ctx);
    REQUIRE(edited.grants.size() == 1);
    CHECK(edited.grants[0].key == inside.grants[0].key);

    // Outside the project, and .git/ (hooks run code): nothing to grant, so
    // those calls always prompt.
    CHECK(write->Disclose({{"path", "/tmp/elsewhere.txt"}, {"content", "x"}}, ctx).grants.empty());
    CHECK(write->Disclose({{"path", ".git/hooks/pre-commit"}, {"content", "x"}}, ctx)
              .grants.empty());
    CHECK(edit->Disclose(EditCall(".git/config", "x", "y"), ctx).grants.empty());
    // Any .git on the path (a nested repository runs its hooks too), in any
    // case (a case-insensitive file system opens .GIT as .git).
    for (const char* git : {"sub/.git/hooks/pre-commit", ".GIT/hooks/pre-commit",
                            "vendor/lib/.Git/config", ".git"}) {
        CAPTURE(git);
        CHECK(write->Disclose({{"path", git}, {"content", "x"}}, ctx).grants.empty());
    }
    // A name that only contains .git is an ordinary file.
    CHECK(write->Disclose({{"path", "docs/.gitignore"}, {"content", "x"}}, ctx).grants.size() == 1);
}

TEST_CASE("disclosure names the destination a symlink hides", "[tools_fs][disclosure]") {
    // The Ask prompt shows the path as the model typed it; a symlink planted
    // in an earlier round must not let the operator consent to "notes" while
    // the write lands in ~/.ssh. The canonical destination is appended
    // whenever it differs from the typed form -- and ONLY then, so ordinary
    // prompts stay clean.
    Fixture f;
    f.Write("real.txt", "x");
    std::error_code ec;
    std::filesystem::create_symlink("real.txt", f.dir.path() / "link.txt", ec);
    REQUIRE_FALSE(ec);

    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto disclosed = tool->Disclose({{"path", "link.txt"}}, ctx);
    CHECK(disclosed.summary.find("link.txt") != std::string::npos);
    CHECK(disclosed.summary.find("resolves to") != std::string::npos);
    CHECK(disclosed.summary.find("real.txt") != std::string::npos);

    const auto plain = tool->Disclose({{"path", "real.txt"}}, ctx);
    CHECK(plain.summary.find("resolves to") == std::string::npos);
}

// --- integration with the permission gate ------------------------------------

TEST_CASE("out-of-workdir access is refused by the executor, not by the tool",
          "[tools_fs][confinement][integration]") {
    // The real tools must participate in the CENTRAL classification rather than
    // each enforcing their own idea of confinement -- that is the entire reason
    // path_confinement_supported()/ExtractPath() exist on the Tool interface.
    Fixture f;
    f.Write("inside.txt", "ok\n");

    tools::ToolRegistry registry;
    registry.Register(tools_fs::MakeReadTool(f.settings));

    // The plugin's real spec (read: allow, dotenv denied) under an operator
    // slice that denies everything outside the project.
    const auto spec = tools_fs::MakePermissionSpec();
    const auto operator_slice =
        tools::ParseStandardSlice(spec, {{"out_of_workdir", "deny"}}, "plugins.d/tools-fs.json");
    tools::PermissionPolicy policy;
    policy.tools = tools::ResolveSpec(spec, "tools-fs", &operator_slice, nullptr);

    testing::UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(registry, checker, policy, tools::PermissionModels{},
                                 tools::PermissionRunMode::Normal);
    auto ctx = f.Context();

    SECTION("a path inside the project root is allowed through") {
        const auto block = executor.Run("t1", "read", {{"path", "inside.txt"}}, ctx);
        CHECK_FALSE(block.is_error);
    }

    SECTION("a path outside it is denied before the tool ever runs") {
        const auto block = executor.Run("t2", "read", {{"path", "/etc/hosts"}}, ctx);
        CHECK(block.is_error);
        const auto& text = std::get<llm::TextBlock>(block.content.front()).text;
        // The executor's wording, not the tool's -- proving which layer decided.
        CHECK(text.find("permission denied") != std::string::npos);
    }

    SECTION("a dotenv file inside it is denied by the spec's default deny globs") {
        f.Write(".env", "SECRET=1\n");
        const auto block = executor.Run("t3", "read", {{"path", ".env"}}, ctx);
        CHECK(block.is_error);
        const auto& text = std::get<llm::TextBlock>(block.content.front()).text;
        CHECK(text.find("permission denied") != std::string::npos);
        CHECK(text.find("SECRET") == std::string::npos);
    }
}

// --- display payloads --------------------------------------------------------

namespace {
nlohmann::json DiffLine(const char* op, const char* text) {
    return nlohmann::json{{"op", op}, {"text", text}};
}
std::string NumberedLines(int count, const char* prefix = "l") {
    std::string text;
    for (int i = 1; i <= count; ++i) text += prefix + std::to_string(i) + "\n";
    return text;
}
}  // namespace

TEST_CASE("DiffDisplay: one changed line is one hunk with real line numbers and 3 lines of "
          "context",
          "[tools_fs][display]") {
    const std::string before = NumberedLines(10);
    std::string after = before;
    after.replace(after.find("l5\n"), 3, "L5\n");

    const auto display = tools_fs::DiffDisplay("a.txt", before, after, false);

    REQUIRE(display.at("kind") == "diff");
    CHECK(display.at("path") == "a.txt");
    CHECK(display.at("created") == false);
    REQUIRE(display.at("hunks").size() == 1);
    const auto& hunk = display.at("hunks")[0];
    CHECK(hunk.at("old_start") == 2);
    CHECK(hunk.at("old_count") == 7);
    CHECK(hunk.at("new_start") == 2);
    CHECK(hunk.at("new_count") == 7);
    REQUIRE(hunk.at("lines").size() == 8);   // l2-l4, -l5, +L5, l6-l8
    CHECK(hunk.at("lines")[0] == DiffLine(" ", "l2"));
    CHECK(hunk.at("lines")[3] == DiffLine("-", "l5"));
    CHECK(hunk.at("lines")[4] == DiffLine("+", "L5"));
    CHECK(hunk.at("lines")[7] == DiffLine(" ", "l8"));
}

TEST_CASE("DiffDisplay: a change deep in a long file keeps its real line numbers",
          "[tools_fs][display]") {
    // Only the change's context of the shared lines is kept now; the
    // numbering must still count every line before it.
    const std::string before = NumberedLines(100000);
    std::string after = before;
    after.replace(after.find("\nl50000\n") + 1, 7, "L50000\nextra\n");
    const auto display = tools_fs::DiffDisplay("a.txt", before, after, false);
    REQUIRE(display.at("hunks").size() == 1);
    const auto& hunk = display.at("hunks")[0];
    CHECK(hunk.at("old_start") == 49997);
    CHECK(hunk.at("old_count") == 7);
    CHECK(hunk.at("new_start") == 49997);
    CHECK(hunk.at("new_count") == 8);
    CHECK(hunk.at("lines")[0] == DiffLine(" ", "l49997"));
    CHECK(hunk.at("lines").back() == DiffLine(" ", "l50003"));
}

TEST_CASE("DiffDisplay: distant changes are separate hunks, near ones merge",
          "[tools_fs][display]") {
    const std::string before = NumberedLines(30);
    std::string distant = before;
    distant.replace(distant.find("l2\n"), 3, "X\n");
    distant.replace(distant.find("l28\n"), 4, "Y\n");
    CHECK(tools_fs::DiffDisplay("a", before, distant, false).at("hunks").size() == 2);

    std::string near = before;   // 6 unchanged lines apart: the contexts touch
    near.replace(near.find("l10\n"), 4, "X\n");
    near.replace(near.find("l17\n"), 4, "Y\n");
    CHECK(tools_fs::DiffDisplay("a", before, near, false).at("hunks").size() == 1);
}

TEST_CASE("DiffDisplay: a created file is one all-added hunk starting at line 1",
          "[tools_fs][display]") {
    const auto display = tools_fs::DiffDisplay("n.txt", "", "a\nb\n", true);
    CHECK(display.at("created") == true);
    REQUIRE(display.at("hunks").size() == 1);
    const auto& hunk = display.at("hunks")[0];
    CHECK(hunk.at("old_start") == 0);
    CHECK(hunk.at("old_count") == 0);
    CHECK(hunk.at("new_start") == 1);
    CHECK(hunk.at("new_count") == 2);
    CHECK(hunk.at("lines")[1] == DiffLine("+", "b"));
}

TEST_CASE("DiffDisplay: no change, binary content, and oversized changes", "[tools_fs][display]") {
    CHECK(tools_fs::DiffDisplay("a", "same\n", "same\n", false).at("hunks").empty());
    CHECK(tools_fs::DiffDisplay("a", std::string("a\0b", 3), "a\n", false).is_null());
    // Too large to review as a diff: no payload, the client shows the text.
    CHECK(tools_fs::DiffDisplay("a", "", NumberedLines(3000), true).is_null());
}

namespace {

// Applies a display's hunks to `before`'s lines: what a reader of the diff
// would reconstruct. Context and removed lines must match `before` where the
// hunk says they are.
std::vector<std::string> ApplyHunks(const std::vector<std::string>& before,
                                    const nlohmann::json& hunks) {
    std::vector<std::string> out;
    std::size_t at = 0;  // next line of `before` not yet copied
    for (const auto& hunk : hunks) {
        const int old_count = hunk.at("old_count").get<int>();
        const std::size_t start =
            static_cast<std::size_t>(hunk.at("old_start").get<int>() - (old_count > 0 ? 1 : 0));
        REQUIRE(start >= at);
        out.insert(out.end(), before.begin() + static_cast<std::ptrdiff_t>(at),
                   before.begin() + static_cast<std::ptrdiff_t>(start));
        at = start;
        for (const auto& line : hunk.at("lines")) {
            const std::string op = line.at("op");
            const std::string text = line.at("text");
            if (op != "+") {
                REQUIRE(at < before.size());
                CHECK(before[at] == text);
                ++at;
            }
            if (op != "-") out.push_back(text);
        }
    }
    out.insert(out.end(), before.begin() + static_cast<std::ptrdiff_t>(at), before.end());
    return out;
}

std::vector<std::string> LinesOf(const std::string& text) {
    std::vector<std::string> out;
    for (const auto line : tools_fs::SplitLines(text)) out.emplace_back(line);
    return out;
}

}  // namespace

TEST_CASE("DiffDisplay: only the changed region is split, and the hunks still rebuild the file",
          "[tools_fs][display]") {
    // The shared bytes at either end are cut at line boundaries before the
    // lines are split; a cut inside a line (a shared prefix or suffix of the
    // changed line) must not leak into the hunks or their numbering.
    const std::string base = NumberedLines(40);
    const auto check = [&](const std::string& before, const std::string& after) {
        CAPTURE(before, after);
        const auto display = tools_fs::DiffDisplay("a", before, after, false);
        REQUIRE(display.is_object());
        CHECK(ApplyHunks(LinesOf(before), display.at("hunks")) == LinesOf(after));
        for (const auto& hunk : display.at("hunks")) {
            int leading = 0;
            for (const auto& line : hunk.at("lines")) {
                if (line.at("op") != " ") break;
                ++leading;
            }
            CHECK(leading <= 3);
        }
    };
    std::string mid_line = base;
    mid_line.replace(mid_line.find("l20\n"), 4, "l20x\n");  // shares "l20" and "\nl21..."
    check(base, mid_line);
    std::string suffix_in_line = base;
    suffix_in_line.replace(suffix_in_line.find("l20\n"), 4, "xl20\n");  // shares "l20\n..."
    check(base, suffix_in_line);
    check(base, "l0\n" + base);                                  // insert at the top
    check(base, base + "l41\n");                                 // append
    check(base, base.substr(base.find('\n') + 1));               // delete the first line
    check(base, base.substr(0, base.size() - 4));                 // delete the last line
    check(base, base.substr(0, base.size() - 1));                 // drop the final newline
    check("x\nx\nx\n", "x\nx\n");                              // repeats
    check("a\nb\na\nb\n", "a\nb\n");
    check("one", "one\ntwo");
    check("", "");
    std::string both_ends = base;
    both_ends.replace(both_ends.find("l2\n"), 3, "X\n");
    both_ends.replace(both_ends.find("l39\n"), 4, "Y\n");
    check(base, both_ends);
}

TEST_CASE("DiffDisplay: a line with no trailing newline diffs as a line", "[tools_fs][display]") {
    const auto display = tools_fs::DiffDisplay("a", "one\ntwo", "one\nTWO", false);
    const auto& lines = display.at("hunks")[0].at("lines");
    CHECK(lines[1] == DiffLine("-", "two"));
    CHECK(lines[2] == DiffLine("+", "TWO"));
}

TEST_CASE("edit returns a diff payload naming the typed path", "[tools_fs][display]") {
    Fixture f;
    f.Write("a.txt", "one\ntwo\nthree\n");
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto replaced = tool->execute(EditCall("a.txt", "two", "2"), ctx);
    REQUIRE_FALSE(replaced.is_error);
    CHECK(replaced.content_text == "Replaced 1 occurrence in a.txt");   // the model's view
    REQUIRE(replaced.display.at("kind") == "diff");
    CHECK(replaced.display.at("path") == "a.txt");
    CHECK(replaced.display.at("hunks")[0].at("lines")[1] == DiffLine("-", "two"));
    CHECK(replaced.display.at("hunks")[0].at("lines")[2] == DiffLine("+", "2"));

    const auto inserted = tool->execute(EditCall("a.txt", "one\n", "one\nnew\n"), ctx);
    REQUIRE_FALSE(inserted.is_error);
    const auto& hunk = inserted.display.at("hunks")[0];
    CHECK(hunk.at("new_start") == 1);
    CHECK(hunk.at("lines")[1] == DiffLine("+", "new"));
}

TEST_CASE("write diffs an overwrite against the previous content; a new file is created",
          "[tools_fs][display]") {
    Fixture f;
    auto tool = tools_fs::MakeWriteTool(f.settings);
    auto ctx = f.Context();

    const auto created = tool->execute({{"path", "n.txt"}, {"content", "x\n"}}, ctx);
    REQUIRE_FALSE(created.is_error);
    CHECK(created.display.at("created") == true);

    const auto overwritten = tool->execute({{"path", "n.txt"}, {"content", "y\n"}}, ctx);
    REQUIRE_FALSE(overwritten.is_error);
    CHECK(overwritten.display.at("created") == false);
    const auto& lines = overwritten.display.at("hunks")[0].at("lines");
    CHECK(lines[0] == DiffLine("-", "x"));
    CHECK(lines[1] == DiffLine("+", "y"));
}

TEST_CASE("read returns a file payload with raw, unnumbered lines", "[tools_fs][display]") {
    Fixture f;
    f.Write("a.py", "alpha\nbeta\n");
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "a.py"}}, ctx);

    REQUIRE(result.display.at("kind") == "file");
    CHECK(result.display.at("path") == "a.py");
    CHECK(result.display.at("start_line") == 1);
    CHECK(result.display.at("end_line") == 2);
    CHECK(result.display.at("total_lines") == 2);
    CHECK(result.display.at("truncated") == false);
    CHECK(result.display.at("lines") == nlohmann::json::array({"alpha", "beta"}));
}

// --- settings ----------------------------------------------------------------

TEST_CASE("fs settings: defaults, overrides, and named refusals", "[tools_fs][settings]") {
    CHECK(tools_fs::ParseFsSettings(nlohmann::json::object()).read_default_limit_lines == 2000);

    const nlohmann::json configured = {{"read", {{"default_limit_lines", 50}}},
                                       {"edit", {{"max_editable_file_bytes", 1024}}}};
    const auto settings = tools_fs::ParseFsSettings(configured);
    CHECK(settings.read_default_limit_lines == 50);
    CHECK(settings.edit_max_editable_file_bytes == 1024);
    CHECK(settings.read_max_line_length == 2000);  // untouched key keeps its default

    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(tools_fs::ParseFsSettings(nlohmann::json("not an object")),
                      ContainsSubstring("plugins.d/tools-fs.json: the top level: must be an object"));
    // A non-positive limit would mean "read nothing", which nobody configures
    // on purpose.
    CHECK_THROWS_WITH(tools_fs::ParseFsSettings({{"read", {{"default_limit_lines", 0}}}}),
                      ContainsSubstring("read.default_limit_lines: must be at least 1"));
    CHECK_THROWS_WITH(tools_fs::ParseFsSettings({{"read", {{"max_line", 10}}}}),
                      ContainsSubstring("read.max_line: unknown field"));
}

TEST_CASE("reading one enormous line does not allocate the whole file",
          "[tools_fs][read][invariant]") {
    // ARCHITECTURE.md promises "memory proportional to `limit`, not file size".
    // std::getline materialized the WHOLE line before anything truncated it, so
    // a minified file with no newline -- and no NUL, so the binary probe passes
    // -- was a full-file allocation to display a couple of thousand characters.
    Fixture f;
    const std::size_t kHuge = 40u * 1024 * 1024;  // 40 MB on one line
    const auto path = f.dir.path() / "minified.js";
    {
        std::ofstream out(path, std::ios::binary);
        const std::string block(1u << 20, 'a');
        for (int i = 0; i < 40; ++i) out << block;
        out << "\n";
    }
    REQUIRE(std::filesystem::file_size(path) > kHuge);

    const auto window = tools::read_window(path, 1, 10, /*max_line_length=*/2000);
    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 1);
    // Truncated to the configured width plus the marker -- never the 40 MB.
    CHECK(window.lines.front().size() < 2100);
    CHECK(window.total_lines == 1);
}

TEST_CASE("a window past the end of a file is empty, not an overflow",
          "[tools_fs][read]") {
    // offset and limit are model-written: `offset + limit - 1` overflowed for
    // values near INT_MAX, and signed overflow is UB rather than a large number.
    Fixture f;
    const auto path = f.dir.path() / "small.txt";
    std::ofstream(path) << "one\ntwo\nthree\n";

    const auto window = tools::read_window(path, 1, std::numeric_limits<int>::max(), 2000);
    REQUIRE(window.ok);
    CHECK(window.lines.size() == 3);
    CHECK_FALSE(window.truncated);
}

TEST_CASE("a NUL past the binary sniff truncates its line with a visible marker",
          "[tools_fs][read][invariant]") {
    // A file that is text in the first 8 KiB but carries a NUL deeper in:
    // strlen stopped at it, so the model was handed a line ending mid-content
    // with nothing saying so -- a corrupted view indistinguishable from a real
    // short line. The marker matches the overlong-line footer's voice.
    Fixture f;
    const auto path = f.dir.path() / "mostly-text.log";
    {
        std::ofstream out(path, std::ios::binary);
        out << "entry before\n";
        for (int i = 0; i < 3000; ++i) out << "pad\n";  // push past the 8 KiB sniff window
        out << "short line" << '\0' << "hidden tail\n";
        out << "entry last\n";
    }

    const auto window = tools::read_window(path, 1, 0 /* no limit */, 2000);
    REQUIRE(window.ok);
    REQUIRE(window.lines.size() == 3003);
    // The NUL line carries the marker; the bytes past the NUL are not rendered
    // as if they were a normal continuation.
    const std::string& nul_line = window.lines[3001];
    CHECK(nul_line.find("NUL byte") != std::string::npos);
    CHECK(nul_line.find("hidden tail") == std::string::npos);
    CHECK(nul_line.substr(0, 10) == "short line");
    // Real lines carry no marker.
    CHECK(window.lines[0] == "entry before");
    CHECK(window.lines[1] == "pad");
    CHECK(window.lines[3002] == "entry last");
}

TEST_CASE("read windows are clamped to the configured ceiling; the clamp is disclosed",
          "[tools_fs][invariant]") {
    // "Memory proportional to `limit`, not file size" was hollow when `limit`
    // was model-controlled: `{"limit": 0}` meant the WHOLE FILE and a 10 GB
    // log was an OOM on the session worker. Everything the model sends is
    // clamped to `read.max_lines`, `limit: 0` included -- and the clamp is
    // disclosed in the footer, because a clipped window presented as the
    // whole file is the false-negative failure shape.
    tools_fs::FsSettings settings;  // default ceiling: 2000
    settings.read_max_lines = 5;
    TempDir dir;
    std::ofstream(dir.path() / "big.txt") << "one\ntwo\nthree\nfour\nfive\nsix\nseven\n";

    auto tool = tools_fs::MakeReadTool(settings);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = dir.path();

    // limit: 0 -- the old "whole file" -- is the ceiling now.
    auto result = tool->execute({{"path", "big.txt"}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("lines per read") != std::string::npos);
    CHECK(result.content_text.find("six") == std::string::npos);  // clipped at 5 lines

    // A model-authored huge limit is clamped the same way.
    result = tool->execute({{"path", "big.txt"}, {"limit", 2000000000}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("lines per read") != std::string::npos);

    // Out-of-range input is the model's mistake to see, not a silent wrap.
    result = tool->execute({{"path", "big.txt"}, {"offset", 3000000000}}, ctx);
    CHECK(result.is_error);
}

TEST_CASE("a to-the-end read of a file under the ceiling is not reported as clipped",
          "[tools_fs][read]") {
    // `limit: 0` asks for the rest of the file. When
    // the rest fits under the ceiling nothing was cut, and a clip notice
    // there sent the model paging past the end.
    tools_fs::FsSettings settings;
    settings.read_max_lines = 5;
    TempDir dir;
    std::ofstream(dir.path() / "short.txt") << "one\ntwo\nthree\nfour\n";
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = dir.path();

    auto read = tools_fs::MakeReadTool(settings);
    auto result = read->execute({{"path", "short.txt"}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("four") != std::string::npos);
    CHECK(result.content_text.find("lines per read") == std::string::npos);

    // Exactly at the ceiling: still nothing cut.
    std::ofstream(dir.path() / "five.txt") << "1\n2\n3\n4\n5\n";
    result = read->execute({{"path", "five.txt"}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("5\t5") != std::string::npos);
    CHECK(result.content_text.find("lines per read") == std::string::npos);

    // Past the ceiling the notice is still there.
    std::ofstream(dir.path() / "ten.txt") << "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n";
    result = read->execute({{"path", "ten.txt"}, {"offset", 2}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("6\t6") != std::string::npos);
    CHECK(result.content_text.find("7\t7") == std::string::npos);
    CHECK(result.content_text.find("lines per read") != std::string::npos);

    // A negative limit is an error.
    CHECK(read->execute({{"path", "ten.txt"}, {"limit", -1}}, ctx).is_error);
}

TEST_CASE("read's one footer: plain, at the line cap, and none at the end of the file",
          "[tools_fs][read]") {
    tools_fs::FsSettings settings;
    settings.read_max_lines = 3;
    TempDir dir;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = dir.path();
    auto read = tools_fs::MakeReadTool(settings);
    std::ofstream(dir.path() / "ten.txt") << "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n";

    // A window the model sized: plain.
    auto result = read->execute({{"path", "ten.txt"}, {"limit", 2}}, ctx);
    CHECK(result.content_text.ends_with("\n[Lines 1\u20132 of 10. Continue with offset=3.]"));

    // Asked past the line cap: the cap is the reason.
    result = read->execute({{"path", "ten.txt"}, {"offset", 4}, {"limit", 50}}, ctx);
    CHECK(result.content_text.ends_with(
        "\n[Lines 4\u20136 of 10; at most 3 lines per read. Continue with offset=7.]"));

    // A window ending at the last line has no footer.
    result = read->execute({{"path", "ten.txt"}, {"offset", 8}, {"limit", 3}}, ctx);
    CHECK(result.content_text == "8\t8\n9\t9\n10\t10\n");

    // Past the end keeps its own message.
    result = read->execute({{"path", "ten.txt"}, {"offset", 20}}, ctx);
    CHECK(result.content_text.find("past the end") != std::string::npos);
}

TEST_CASE("the clip notice is decided before the byte budget cuts the window",
          "[tools_fs][read]") {
    // The budget sets `truncated` for its own reason; the clip notice must
    // follow only what the line ceiling did.
    tools_fs::FsSettings settings;
    settings.read_max_lines = 5;
    settings.read_max_bytes = 8;
    TempDir dir;
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = dir.path();
    auto read = tools_fs::MakeReadTool(settings);

    // Under the ceiling, cut only by the budget: the budget note alone.
    std::ofstream(dir.path() / "four.txt") << "aaa\nbbb\nccc\nddd\n";
    auto result = read->execute({{"path", "four.txt"}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("stopped at its size limit") != std::string::npos);
    CHECK(result.content_text.find("lines per read") == std::string::npos);

    // Past the ceiling and over the budget: both notes.
    std::ofstream(dir.path() / "nine.txt") << "a\nb\nc\nd\ne\nf\ng\nh\ni\n";
    result = read->execute({{"path", "nine.txt"}, {"limit", 0}}, ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("stopped at its size limit") != std::string::npos);
    CHECK(result.content_text.find("lines per read") != std::string::npos);
}

// --- review wave: CRLF, disclosure, settings, diff ---------------------------

TEST_CASE("edit matches an LF old_str in a CRLF file and keeps CRLF", "[tools_fs][edit]") {
    Fixture f;
    f.Write("w.txt", "alpha\r\nbeta\r\ngamma\r\n");
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute(EditCall("w.txt", "alpha\nbeta", "A\nB"), ctx);
    REQUIRE_FALSE(result.is_error);
    CHECK(f.Read("w.txt") == "A\r\nB\r\ngamma\r\n");

    // A single-line old_str matches exactly, yet a multi-line new_str still
    // lands as CRLF: the model cannot write the \r it never sees.
    REQUIRE_FALSE(tool->execute(EditCall("w.txt", "gamma", "g\nG"), ctx).is_error);
    CHECK(f.Read("w.txt") == "A\r\nB\r\ng\r\nG\r\n");

    // An anchored insert lands as CRLF lines, never a bare LF one.
    f.Write("i.txt", "one\r\ntwo\r\n");
    REQUIRE_FALSE(tool->execute(EditCall("i.txt", "one\n", "one\na\nb\n"), ctx).is_error);
    CHECK(f.Read("i.txt") == "one\r\na\r\nb\r\ntwo\r\n");

    // A mixed file is edited byte-exact.
    f.Write("m.txt", "one\r\ntwo\n");
    REQUIRE_FALSE(tool->execute(EditCall("m.txt", "one", "a\nb"), ctx).is_error);
    CHECK(f.Read("m.txt") == "a\nb\r\ntwo\n");
}

TEST_CASE("disclosure does not call a cosmetic ./ or // spelling a redirect",
          "[tools_fs][disclosure]") {
    Fixture f;
    std::filesystem::create_directories(f.dir.path() / "sub");
    f.Write("sub/a.txt", "x");
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    CHECK(tool->Disclose({{"path", "./sub/a.txt"}}, ctx).summary.find("resolves to") ==
          std::string::npos);
    CHECK(tool->Disclose({{"path", "sub//a.txt"}}, ctx).summary.find("resolves to") ==
          std::string::npos);
    // A new file (write) resolves the same way.
    auto write = tools_fs::MakeWriteTool(f.settings);
    CHECK(write->Disclose({{"path", "./sub/new.txt"}, {"content", "x"}}, ctx)
              .summary.find("resolves to") == std::string::npos);
}

TEST_CASE("a default read under a smaller ceiling is not reported as clipped",
          "[tools_fs][read]") {
    // The default window is not something the model asked for; clipping it to
    // the ceiling is configuration, and the truncation footer already says
    // how to page on.
    Fixture f;
    f.settings.read_max_lines = 2;  // default_limit_lines stays 2000
    f.Write("a.txt", "one\ntwo\nthree\n");
    auto tool = tools_fs::MakeReadTool(f.settings);
    auto ctx = f.Context();

    const auto result = tool->execute({{"path", "a.txt"}}, ctx);
    REQUIRE_FALSE(result.is_error);
    CHECK(result.content_text.find("three") == std::string::npos);
    CHECK(result.content_text.find("lines per read") == std::string::npos);
    CHECK(result.content_text.find("Continue with offset=3.") != std::string::npos);
}

TEST_CASE("fs settings refuse huge, fractional and contradictory values",
          "[tools_fs][settings]") {
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(tools_fs::ParseFsSettings({{"read", {{"max_lines", 5000000000LL}}}}),
                      ContainsSubstring("read.max_lines: must be at most"));
    CHECK_THROWS_WITH(
        tools_fs::ParseFsSettings({{"read", {{"default_limit_lines", 500}, {"max_lines", 100}}}}),
        ContainsSubstring("read.default_limit_lines: must not exceed read.max_lines"));
    CHECK_THROWS_WITH(tools_fs::ParseFsSettings({{"read", {{"max_lines", 99.5}}}}),
                      ContainsSubstring("read.max_lines: must be an integer"));
}

TEST_CASE("write and edit results name the path as typed", "[tools_fs][write][edit]") {
    Fixture f;
    auto write = tools_fs::MakeWriteTool(f.settings);
    auto edit = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    CHECK(write->execute({{"path", "sub/w.txt"}, {"content", "abc"}}, ctx).content_text ==
          "Created sub/w.txt (3 bytes)");
    CHECK(write->execute({{"path", "sub/w.txt"}, {"content", "ab"}}, ctx).content_text ==
          "Wrote sub/w.txt (2 bytes)");
    CHECK(edit->execute(EditCall("sub/w.txt", "ab", "abc"), ctx).content_text ==
          "Replaced 1 occurrence in sub/w.txt");
}

TEST_CASE("DiffDisplay: a change to the final newline alone is a visible change",
          "[tools_fs][display]") {
    const auto added = tools_fs::DiffDisplay("a", "one\ntwo", "one\ntwo\n", false);
    REQUIRE(added.at("hunks").size() == 1);
    const auto& lines = added.at("hunks")[0].at("lines");
    CHECK(lines[1] == nlohmann::json({{"op", "-"}, {"text", "two"}}));
    CHECK(lines[2] == nlohmann::json({{"op", "+"}, {"text", "two"}}));

    CHECK(tools_fs::DiffDisplay("a", "one\n", "one\n", false).at("hunks").empty());
}

// --- pre-1.3 review: linear matching, bounded previews and diffs ------------

TEST_CASE("edit counts and replaces a periodic old_str in one linear pass",
          "[tools_fs][edit]") {
    // "aaaa..." in "aaaa...": a restarting find compared old_str's bytes at
    // every offset (file x old_str bytes); the counts must still be exact.
    Fixture f;
    const std::string file(200000, 'a');
    const std::string old_str(100000, 'a');
    f.Write("p.txt", file);
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    const auto refused = tool->execute(EditCall("p.txt", old_str, "b"), ctx);
    REQUIRE(refused.is_error);
    CHECK(refused.content_text.find("appears 100001 times") != std::string::npos);
    CHECK(refused.content_text.find("replace 2 occurrences") != std::string::npos);

    nlohmann::json all = EditCall("p.txt", old_str, "b");
    all["replace_all"] = true;
    const auto replaced = tool->execute(all, ctx);
    REQUIRE_FALSE(replaced.is_error);
    CHECK(f.Read("p.txt") == "bb");

    // Partial overlaps and a needle that restarts mid-match.
    f.Write("q.txt", "abababa aabaab");
    nlohmann::json q = EditCall("q.txt", "aba", "X");
    q["replace_all"] = true;
    REQUIRE_FALSE(tool->execute(q, ctx).is_error);
    CHECK(f.Read("q.txt") == "XbX aXab");
    f.Write("r.txt", "aaabaab");
    nlohmann::json r = EditCall("r.txt", "aab", "Y");
    r["replace_all"] = true;
    REQUIRE_FALSE(tool->execute(r, ctx).is_error);
    CHECK(f.Read("r.txt") == "aYY");
}

TEST_CASE("edit's not-found error names mixed line endings", "[tools_fs][edit]") {
    Fixture f;
    f.Write("m.txt", "one\r\ntwo\nthree\n");
    auto tool = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();
    const auto result = tool->execute(EditCall("m.txt", "one\ntwo", "x"), ctx);
    REQUIRE(result.is_error);
    CHECK(result.content_text.find("mixes CRLF and LF") != std::string::npos);
    // A plain miss keeps the plain advice.
    const auto plain = tool->execute(EditCall("m.txt", "four", "x"), ctx);
    CHECK(plain.content_text.find("copy the text exactly") != std::string::npos);
}

TEST_CASE("the permission preview is bounded by bytes, and edit shows its replacement",
          "[tools_fs][disclosure][preview]") {
    Fixture f;
    auto write = tools_fs::MakeWriteTool(f.settings);
    auto edit = tools_fs::MakeEditTool(f.settings);
    auto ctx = f.Context();

    // One huge line is cut, not copied whole.
    const std::string huge(1000000, 'x');
    const auto cut = write->Disclose({{"path", "a.txt"}, {"content", huge}}, ctx).preview;
    CHECK(cut.size() <= tools_fs::kPermissionPreviewMaxBytes + 64);
    CHECK(cut.find("cut at the preview's size limit") != std::string::npos);

    // A long old_str leaves room for new_str, under one footer.
    std::string old_str;
    for (int i = 0; i < 50; ++i) {
        old_str += "old";
        old_str += std::to_string(i);
        old_str += '\n';
    }
    const auto preview =
        edit->Disclose(EditCall("a.txt", old_str, "new1\nnew2\nnew3\nnew4\nnew5\n"), ctx).preview;
    CHECK(preview.find("+ new1\n") != std::string::npos);
    CHECK(preview.find("+ new5\n") != std::string::npos);
    CHECK(preview.find("… 15 more lines") != std::string::npos);
    std::size_t footers = 0;
    for (std::size_t at = preview.find("… "); at != std::string::npos;
         at = preview.find("… ", at + 1)) {
        ++footers;
    }
    CHECK(footers == 1);
    CHECK(std::count(preview.begin(), preview.end(), '\n') ==
          static_cast<std::ptrdiff_t>(tools_fs::kPermissionPreviewMaxLines + 1));

    // A byte-heavy old_str leaves room for new_str too; a cut line and
    // omitted lines both say so.
    const std::string heavy(2 * tools_fs::kPermissionPreviewMaxBytes, 'o');
    const auto bytes =
        edit->Disclose(EditCall("a.txt", heavy + "\nold tail\n", "replacement\n"), ctx).preview;
    CAPTURE(bytes.size());
    CHECK(bytes.find("+ replacement\n") != std::string::npos);
    CHECK(bytes.find("cut at the preview's size limit") != std::string::npos);
    CHECK(bytes.find("… 1 more line") != std::string::npos);
    CHECK(bytes.size() <= tools_fs::kPermissionPreviewMaxBytes + 128);
}

TEST_CASE("read's continue offset does not wrap at the last int line", "[tools_fs][read]") {
    tools::FileWindow window;
    window.lines = {"x"};
    window.start_line = std::numeric_limits<int>::max();
    window.end_line = std::numeric_limits<int>::max();
    window.total_lines = std::numeric_limits<std::int64_t>::max();
    window.truncated = true;
    window.ok = true;
    CHECK(tools_fs::RenderWindow(window).find("offset=2147483648") != std::string::npos);
}

TEST_CASE("DiffDisplay: changes far apart in many short lines are two hunks, numbered right",
          "[tools_fs][display]") {
    // Every unchanged line between the two changes used to be an edit of its
    // own; the run between them is collapsed now, and must still count.
    std::string before = "first\n";
    before += NumberedLines(100000);
    before += "last\n";
    std::string after = "FIRST\n";
    after += NumberedLines(100000);
    after += "LAST\n";
    const auto display = tools_fs::DiffDisplay("a", before, after, false);
    REQUIRE(display.is_object());
    const auto& hunks = display.at("hunks");
    REQUIRE(hunks.size() == 2);
    CHECK(hunks[0].at("old_start") == 1);
    CHECK(hunks[0].at("old_count") == 4);
    CHECK(hunks[1].at("old_start") == 99999);
    CHECK(hunks[1].at("old_count") == 4);
    CHECK(hunks[1].at("new_start") == 99999);
    CHECK(ApplyHunks(LinesOf(before), hunks) == LinesOf(after));

    // Seven and eight unchanged lines apart: two hunks either side of the
    // collapse, and both rebuild the file.
    const std::string base = NumberedLines(40);
    for (const char* second : {"l18\n", "l19\n"}) {
        std::string changed = base;
        changed.replace(changed.find("l10\n"), 4, "X\n");
        changed.replace(changed.find(second), 4, "Y\n");
        const auto two = tools_fs::DiffDisplay("a", base, changed, false);
        REQUIRE(two.is_object());
        CHECK(two.at("hunks").size() == 2);
        CHECK(ApplyHunks(LinesOf(base), two.at("hunks")) == LinesOf(changed));
    }
}

TEST_CASE("DiffDisplay: no payload past the region's line cap or the hunks' byte cap",
          "[tools_fs][display]") {
    // Changed at both ends of more lines than the cap: not split at all.
    const std::string lines(tools_fs::kMaxDiffRegionLines + 10, '\n');
    std::string before = "a";
    before += lines;
    before += "b\n";
    std::string after = "A";
    after += lines;
    after += "B\n";
    CHECK(tools_fs::DiffDisplay("a", before, after, false).is_null());

    // One character of a long minified line: one line, but past the bytes.
    std::string line(tools_fs::kMaxDiffHunkBytes, 'x');
    std::string changed = line;
    changed[changed.size() / 2] = 'y';
    CHECK(tools_fs::DiffDisplay("a", line, changed, false).is_null());
    CHECK(tools_fs::DiffDisplay("a", "short\n", "SHORT\n", false).is_object());
}
