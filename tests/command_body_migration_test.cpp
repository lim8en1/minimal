// --migrate-config's rewrite of commands-md bodies from the placeholder
// syntax they had into templates (startup/command_body_migration.hpp). Golden:
// each old file, rewritten and loaded by commands-md, renders exactly what the
// old renderer made of it (the expected strings are the old renderer's
// output, as its own tests held it).

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "../../plugins/server/commands-md/commands_md.hpp"
#include "commands_core_fixture.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/startup/command_body_migration.hpp"
#include "minimal/startup/config_migration.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/permission_model.hpp"

using namespace minimal;

namespace {

struct Golden {
    const char* name;
    std::string old_text;
    std::vector<std::vector<std::string>> invocations;  // positional args, each
    std::vector<std::string> expected;                  // the old renderer's output, each
};

std::vector<Golden> Goldens() {
    return {
        // examples/commands/greet.md as it shipped.
        {"greet",
         "---\ndescription: Greet someone in the session\nargs: [name]\noptional: [tone]\n---\n"
         "Greet {name} in a sentence or two. Tone (warm when blank): {tone}\n",
         {{"Ada"}, {"Ada", "formally"}},
         {"Greet Ada in a sentence or two. Tone (warm when blank): \n",
          "Greet Ada in a sentence or two. Tone (warm when blank): formally\n"}},
        // Positions, past the required ones and past what was typed; an
        // all-digit token no argument can match; the joined list.
        {"positions", "---\nargs: [a]\n---\n{1}|{2}|{10}|{0}|{01}|{args}|{a}\n",
         {{"x"}, {"x", "y"}},
         {"x|||||x|x\n", "x|y||||x y|x\n"}},
        // Sources: text and JSON, raw and as JSON, fields by name and by a
        // key that is no name.
        {"sources",
         "---\nargs: [file]\nsources:\n"
         "  doc:\n    run: [\"/bin/echo\", \"say \\\"hi\\\"\\tnow\"]\n"
         "  meta:\n    run: [\"/bin/echo\", \"{\\\"n\\\": 3, \\\"s\\\": \\\"t\\\", "
         "\\\"total due\\\": [1]}\"]\n"
         "    output: {type: json, fields: [n, s, total due]}\n"
         "---\n"
         "{\"text\": {doc|json}, \"file\": {file|json}, \"n\": {output:meta.n|json}, "
         "\"s\": {output:meta.s|json}, \"sv\": \"{output:meta.s}\", \"nv\": {output:meta.n}, "
         "\"due\": {output:meta.total due|json}, \"duev\": {output:meta.total due}, "
         "\"meta\": {meta|json}, \"p\": [{1|json}, {2|json}, {01|json}], \"a\": {args|json}}\n"
         "raw: {meta} / {doc}\n",
         {{"f"}},
         {"{\"text\": \"say \\\"hi\\\"\\tnow\", \"file\": \"f\", \"n\": 3, \"s\": \"t\", "
          "\"sv\": \"t\", \"nv\": 3, \"due\": [1], \"duev\": [1], "
          "\"meta\": {\"n\":3,\"s\":\"t\",\"total due\":[1]}, \"p\": [\"f\", \"\", \"\"], "
          "\"a\": \"f\"}\n"
          "raw: {\"n\": 3, \"s\": \"t\", \"total due\": [1]} / say \"hi\"\tnow\n"}},
        // Literal braces: what would open a tag now stays text, beside
        // placeholders and tokens naming nothing.
        {"braces",
         "---\nargs: [x]\n---\n{{x}} {%x%} {#x#} {{ .Name }} {\"q\": \"{x}\"} {nope} "
         "{x|yaml} {{{x}}} {\n{",
         {{"v"}},
         {"{v} {%x%} {#x#} {{ .Name }} {\"q\": \"v\"} {nope} {x|yaml} {{v}} {\n{"}},
        // A placeholder that rendered nothing between braces that then meet.
        {"meeting", "---\n---\n{{0}{\n", {{}}, {"{{\n"}},
        // No frontmatter at all.
        {"bare", "Fix {1} because {args}.\n", {{"it", "now"}}, {"Fix it because it now.\n"}},
        // A placeholder that rendered nothing joining text into what looks
        // like one ({1}), which a second run must not take for one; a name
        // with a '-'.
        {"joined", "---\noptional: [pr-number]\n---\n{1{0}} {{0}args} #{pr-number}\n",
         {{"7"}}, {"{1} {args} #7\n"}},
    };
}

commands::CommandResult Run(commands::CommandRegistry& registry, testing::CommandFixture& fixture,
                            const std::string& name, std::vector<std::string> positional) {
    fixture.confirmations.answer = "submit";
    commands::CommandArgs args;
    args.positional = std::move(positional);
    commands::CommandContext context(&fixture, fixture.registry_presets_for_test(),
                                     fixture.confirmations, common::DefaultLogger());
    return commands::Dispatch(registry, name, args, context, /*busy=*/false);
}

}  // namespace

TEST_CASE("a body in the old placeholder syntax, rewritten, renders what it did",
          "[config_migration][commands][golden]") {
    for (const auto& golden : Goldens()) {
        INFO(golden.name);
        const auto rewritten = startup::TemplateCommandBody(golden.old_text, "f.md");
        REQUIRE(rewritten);
        CAPTURE(*rewritten);
        std::vector<std::string> notes;
        startup::NoteCommandBody(*rewritten, "f.md", "", notes);
        CHECK(notes.empty());
        // The frontmatter is kept byte for byte.
        const auto head = golden.old_text.size() -
                          config::parse_frontmatter_markdown(golden.old_text).body.size();
        CHECK(rewritten->substr(0, head) == golden.old_text.substr(0, head));
        // A second run changes nothing.
        CHECK_FALSE(startup::TemplateCommandBody(*rewritten, "f.md"));

        testing::CommandFixture fixture;
        testing::TempDir dir;
        std::ofstream(dir.path() / (std::string(golden.name) + ".md")) << *rewritten;
        commands::CommandRegistry registry;
        for (auto& command : commands_md::LoadCommands({{dir.path(), true}})) {
            registry.Register(std::move(command));
        }
        REQUIRE(registry.Find(golden.name) != nullptr);
        for (std::size_t i = 0; i < golden.invocations.size(); ++i) {
            const auto result = Run(registry, fixture, golden.name, golden.invocations[i]);
            CAPTURE(i, result.message);
            REQUIRE(result.status == commands::CommandResult::Status::kOk);
            REQUIRE(fixture.submitted_turns().size() == i + 1);
            CHECK(fixture.submitted_turns()[i] == golden.expected[i]);
        }
    }
}

TEST_CASE("the body rewrite writes the documented template for each old form",
          "[config_migration][commands]") {
    const auto body = [](const std::string& text) {
        const auto out = startup::TemplateCommandBody(text, "f.md");
        return out ? config::parse_frontmatter_markdown(*out).body : std::string("<unchanged>");
    };
    const std::string head =
        "---\nargs: [a]\noptional: [b]\nsources:\n  s: {sh: \"echo\"}\n"
        "  j: {sh: \"echo {}\", output: {type: json, fields: [f]}}\n---\n";
    CHECK(body(head + "{args} {a} {b} {s} {j}") ==
          "{{ args }} {{ a }} {{ b }} {{ s }} {{ j }}");
    CHECK(body(head + "{1} {2}") ==
          "{{ positional.0 }} {{ default(positional.1, \"\") }}");
    CHECK(body(head + "{a|json} {1|json} {2|json} {j|json} {output:j.f} {output:j.f|json}") ==
          "{{ json.a }} {{ json.positional.0 }} {{ default(json.positional.1, \"\\\"\\\"\") }} "
          "{{ json.j }} {{ output.j.f }} {{ json.output.j.f }}");
    CHECK(body(head + "{{ \"{a}\" }} {a}") == "{{ \"{\" }}{ \"{{ a }}\" }} {{ a }}");
    // The same alone compiles, its placeholder inside a tag: a template
    // already, which is the one reading this rewrite cannot tell apart.
    CHECK(body(head + "{{ \"{a}\" }}") == "<unchanged>");
    // A placeholder inside a template's string is inside its tag.
    CHECK(body(head + "{{ \"}}\" + \"{a}\" }}") == "<unchanged>");
    // Placeholders that all rendered nothing keep a body: its empty prompt
    // stays an error, not the no-body mode.
    CHECK(body(head + "{0}\n") == "{{ \"\" }}\n");
    // Nothing the old body filled in: left as it is.
    CHECK(body(head + "{nope} {output:s.f} {output:j.g} {x|yaml}") == "<unchanged>");
}

TEST_CASE("the body rewrite leaves a template alone, and what will not load is said",
          "[config_migration][commands]") {
    // A template already: its old-looking placeholders sit inside its tags.
    CHECK_FALSE(startup::TemplateCommandBody("---\nargs: [a]\n---\n{{a}} {% if a %}yes{% endif %}\n",
                                             "t.md"));
    // Outside a tag it is the old syntax, whatever else the body holds.
    CHECK(startup::TemplateCommandBody("---\nargs: [a]\n---\n{{ a }} {a}\n", "m.md"));

    // A body that is neither: said, not rewritten, placed in the file.
    const std::string broken = "---\ndescription: d\n---\nok\nBroken {{ here ) }}\n";
    CHECK_FALSE(startup::TemplateCommandBody(broken, "b.md"));
    std::vector<std::string> notes;
    startup::NoteCommandBody(broken, "b.md", " (x)", notes);
    REQUIRE(notes.size() == 1);
    CHECK_THAT(notes[0], Catch::Matchers::StartsWith("b.md:5:16: its body does not compile as a "
                                                     "template (expected expression close") &&
                             Catch::Matchers::EndsWith("fix it by hand (x)"));
    notes.clear();

    // A frontmatter that does not parse is named.
    CHECK_THROWS_WITH(startup::TemplateCommandBody("---\n[unclosed\n---\n{a}\n", "y.md"),
                      Catch::Matchers::StartsWith("y.md: its frontmatter does not parse"));

    // A declared name the template cannot read is rewritten all the same,
    // and named.
    const std::string names = "---\nargs: [output, a.b]\n---\n{output} {a.b}\n";
    const auto rewritten = startup::TemplateCommandBody(names, "n.md");
    REQUIRE(rewritten);
    startup::NoteCommandBody(*rewritten, "n.md", "", notes);
    REQUIRE(notes.size() == 2);
    CHECK_THAT(notes[0], Catch::Matchers::ContainsSubstring("n.md: the name 'output' is reserved"));
    CHECK_THAT(notes[1], Catch::Matchers::ContainsSubstring("the name 'a.b' cannot be read"));
}

TEST_CASE("the migration reports a command body that will not load, rewritten or not",
          "[config_migration][commands]") {
    tools::PermissionModelRegistry models;
    testing::TempDir config;
    std::filesystem::create_directories(config.path() / "commands");
    std::ofstream(config.path() / "commands" / "broken.md") << "Broken {{ here ) }}\n";
    std::ofstream(config.path() / "commands" / "named.md") << "---\nargs: [json]\n---\n{json}\n";
    const auto report = startup::MigrateConfig(config.path(), models, /*dry_run=*/false);
    CHECK(report.errors.empty());
    const auto said = [&](const std::string& text) {
        return std::any_of(report.notes.begin(), report.notes.end(), [&](const std::string& note) {
            return note.find(text) != std::string::npos;
        });
    };
    CHECK(said("commands/broken.md:1:16: its body does not compile as a template"));
    CHECK(said("commands/named.md: the name 'json' is reserved"));
    REQUIRE(report.files.size() == 1);   // named.md's body, rewritten
    CHECK(report.files[0].second == "---\nargs: [json]\n---\n{{ json }}\n");
}

TEST_CASE("the example commands render what they did before bodies were templates",
          "[config_migration][commands][golden][examples]") {
    // The files as shipped, loaded from examples/; the expected prompts are
    // what the old renderer made of their old bodies.
    testing::CommandFixture fixture;
    commands::CommandRegistry registry;
    for (auto& command : commands_md::LoadCommands(
             {{std::filesystem::path(MINIMAL_EXAMPLES_DIR) / "commands", true}})) {
        registry.Register(std::move(command));
    }

    REQUIRE(Run(registry, fixture, "greet", {"Ada"}).status ==
            commands::CommandResult::Status::kOk);
    REQUIRE(Run(registry, fixture, "greet", {"Ada", "formally"}).status ==
            commands::CommandResult::Status::kOk);
    const auto doc = fixture.project_root() / "invoice.txt";
    std::ofstream(doc) << "Total: 12.50 EUR\n\"paid\"\n";
    const auto extract = Run(registry, fixture, "extract-total", {doc.string()});
    CAPTURE(extract.message);
    REQUIRE(extract.status == commands::CommandResult::Status::kOk);

    REQUIRE(fixture.submitted_turns().size() == 3);
    CHECK(fixture.submitted_turns()[0] ==
          "Greet Ada in a sentence or two. Tone (warm when blank): \n");
    CHECK(fixture.submitted_turns()[1] ==
          "Greet Ada in a sentence or two. Tone (warm when blank): formally\n");
    CHECK(fixture.submitted_turns()[2] == "{\"text\": \"Total: 12.50 EUR\\n\\\"paid\\\"\"}\n");
}
