// --migrate-config's rewrite of commands-md sources from the syntax they had
// -- `sh:` scripts, and `{name}` in `run:` entries -- into `run:` argv
// templates (startup/command_body_migration.hpp). Golden: each old file,
// rewritten and loaded by commands-md, submits exactly what the old plugin
// did. The sources print their argv (printf '[%s]') or what the script made
// of its values, so a prompt holds both; the expected strings are the old
// plugin's output, checked against it before its substitution code went.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../plugins/server/commands-md/commands_md.hpp"
#include "commands_core_fixture.hpp"
#include "minimal/commands/command_dispatcher.hpp"
#include "minimal/common/read_file.hpp"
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
    std::vector<std::string> expected;                  // what the old plugin submitted, each
    std::vector<std::string> notes = {};                // what the rewrite says changed
};

// A value no quoting context may change: quotes of both kinds, an
// expansion, a command substitution, a backslash, a glob, runs of spaces.
const std::string kHostile = "a'b\"c$HOME`x`\\d  e * 'f'";

std::vector<Golden> Goldens() {
    return {
        // run: entries -- each placeholder form, optionals (an entry naming an
        // unfilled one was omitted whole), and text the old syntax left
        // literal: tokens naming nothing, JSON, shell braces, what opens a
        // template tag now, a placeholder that rendered nothing joining text
        // into what looks like one.
        {"entries",
         R"(---
args: [a]
optional: [o, p]
sources:
  x:
    run: ["printf", "[%s]", "{a}", "{1}", "{args}", "pre-{a}-post", "{o}", "--n={o}",
          "{o}{p}", "{nope}", "{a|json}", "{{a}}", "{\"q\": \"{a}\"}", "${HOME}",
          "{% x %}", "{# c #}", "{1{0}}"]
---
{{ x }}
)",
         {{"A"}, {"A", "O"}, {"A", "O", "P"}, {"A b", "O o"}},
         {"[A][A][A][pre-A-post][{nope}][{a|json}][{A}][{\"q\": \"A\"}][${HOME}][{% x %}]"
          "[{# c #}][{1}]\n",
          "[A][A][A O][pre-A-post][O][--n=O][{nope}][{a|json}][{A}][{\"q\": \"A\"}][${HOME}]"
          "[{% x %}][{# c #}][{1}]\n",
          "[A][A][A O P][pre-A-post][O][--n=O][OP][{nope}][{a|json}][{A}][{\"q\": \"A\"}]"
          "[${HOME}][{% x %}][{# c #}][{1}]\n",
          "[A b][A b][A b O o][pre-A b-post][O o][--n=O o][{nope}][{a|json}][{A b}]"
          "[{\"q\": \"A b\"}][${HOME}][{% x %}][{# c #}][{1}]\n"}},
        // An entry reads the sources before its own, raw and by field (a key
        // that is no name too); a later source, or a field not declared,
        // stayed literal.
        {"earlier",
         R"(---
sources:
  j:
    run: ["printf", "%s", "{\"f\": \"F v\", \"n\": 3, \"l\": [1, 2], \"key x\": \"K\"}"]
    output: {type: json, fields: [f, n, l, key x]}
  t:
    run: ["printf", "text out\n\n"]
  y:
    run: ["printf", "[%s]", "{j}", "{t}", "{output:j.f}", "{output:j.n}", "{output:j.l}",
          "{output:j.key x}", "{later}", "{output:later.g}", "{output:j.missing}", "{t|json}"]
  later:
    run: ["printf", "%s", "{\"g\": 1}"]
    output: {type: json, fields: [g]}
---
{{ y }}
)",
         {{}},
         {"[{\"f\": \"F v\", \"n\": 3, \"l\": [1, 2], \"key x\": \"K\"}][text out][F v][3][[1,2]]"
          "[K][{later}][{output:later.g}][{output:j.missing}][{t|json}]\n"},
         {"f.md: source 'y': run entry 3 (\"{j}\"), 4 (\"{t}\"), 5 (\"{output:j.f}\"), 6 "
          "(\"{output:j.n}\"), 7 (\"{output:j.l}\"), 8 (\"{output:j.key x}\") passed an empty "
          "argument"}},
        // sh: -- a placeholder in each quoting context, in command
        // substitutions (a context of their own), in arithmetic, in heredoc
        // bodies, and in a comment (left alone).
        {"contexts",
         R"(---
args: [v]
sources:
  bare: {sh: "printf '%s' {1}"}
  dq: {sh: "printf '%s' \"{1}\""}
  sq: {sh: "printf '%s' '{1}'"}
  mid: {sh: "printf '%s' \"<{v}>\""}
  nsq: {sh: "printf '%s' \"$(printf '%s' '{1}')\""}
  ndq: {sh: "printf '%s' \"$(printf '%s' \"{1}\")\""}
  tick: {sh: "printf '%s' \"`printf '%s' '{1}'`\""}
  deep: {sh: "printf '%s' \"$( (printf '%s' '{1}') )\""}
  math: {sh: "printf '%s:%s' $((1 << 2)) \"{1}\""}
  doc: {sh: "cat <<EOF\n$(printf '%s' '{1}')|$(printf '%s' {1})|{1}\nEOF\n"}
  tabs: {sh: "cat <<-EOF\n\t<{1}>\n\tEOF\n"}
  note: {sh: "printf ok # {1}"}
---
bare={{ bare }}|dq={{ dq }}|sq={{ sq }}|mid={{ mid }}|nsq={{ nsq }}|ndq={{ ndq }}
tick={{ tick }}|deep={{ deep }}|math={{ math }}|doc={{ doc }}|tabs={{ tabs }}|note={{ note }}
)",
         {{kHostile}},
         {"bare=" + kHostile + "|dq=" + kHostile + "|sq=" + kHostile + "|mid=<" + kHostile +
          ">|nsq=" + kHostile + "|ndq=" + kHostile + "\ntick=" + kHostile + "|deep=" +
          kHostile + "|math=4:" + kHostile + "|doc=" + kHostile + "|" + kHostile + "|" +
          kHostile + "|tabs=<" + kHostile + ">|note=ok\n"}},
        // sh: values by name, in any order, repeated, past nine of them, an
        // optional that was given; a source's name (which a script never
        // saw), and text that opens a template tag now, stay literal.
        {"values",
         R"(---
args: [a1, a2, a3, a4, a5, a6, a7, a8, a9, a10]
optional: [o]
sources:
  many: {sh: "printf '%s,' {a1} {a2} {a3} {a4} {a5} {a6} {a7} {a8} {a9} {a10} \"{a10}0\""}
  order: {sh: "printf '%s|%s|%s|%s' {2} \"{1}\" '{2}' \"{args}\""}
  opt: {sh: "printf '<%s>' \"{o}\""}
  src: {sh: "printf '%s' 'got:{many}'"}
  braces: {sh: "v=abcd; printf '%s %s' \"${#v}\" '{\"n\": {1}} {{x}} {%y%} {#z#}'"}
---
{{ many }}/{{ order }}/{{ opt }}/{{ src }}/{{ braces }}
)",
         {{"v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "O"}},
         {"v1,v2,v3,v4,v5,v6,v7,v8,v9,v10,v100,/v2|v1|v2|v1 v2 v3 v4 v5 v6 v7 v8 v9 v10 O/<O>/"
          "got:{many}/4 {\"n\": v1} {{x}} {%y%} {#z#}\n"},
         {"f.md: source 'opt': with the optional argument 'o' not given it ran nothing"}},
        // sh: positions with no required argument, and an all-digit token no
        // argument can match (always empty), in each context.
        {"positions",
         R"(---
sources:
  p: {sh: "printf '[%s]' {1} \"{0}\" {0} '{0}' \"{args}\" \"<{01}>\""}
---
{{ p }}
)",
         {{"x y"}},
         {"[x y][][][][x y][<>]\n"},
         {"f.md: source 'p': an empty value among {1}, {args} is now left out"}},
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

bool AnyContains(const std::vector<std::string>& notes, const std::string& text) {
    return std::any_of(notes.begin(), notes.end(), [&](const std::string& note) {
        return note.find(text) != std::string::npos;
    });
}

// The sources of `text` as rewritten, each source's argv.
std::vector<std::vector<std::string>> Argvs(const std::string& text) {
    std::vector<std::string> notes;
    const auto out = startup::TemplateCommandSources(text, "f.md", "f.md.pre-migrate", notes);
    std::vector<std::vector<std::string>> argvs;
    if (!out) return argvs;
    const auto parsed = config::parse_frontmatter_markdown(*out);
    for (const auto& source : parsed.frontmatter["sources"]) {
        argvs.push_back(source.second["run"].as<std::vector<std::string>>());
    }
    return argvs;
}

}  // namespace

TEST_CASE("sources in the old syntax, rewritten, run what they did",
          "[config_migration][commands][golden]") {
    for (const auto& golden : Goldens()) {
        INFO(golden.name);
        std::vector<std::string> notes;
        const auto rewritten =
            startup::TemplateCommandSources(golden.old_text, "f.md", "f.md.pre-migrate", notes);
        REQUIRE(rewritten);
        CAPTURE(*rewritten, notes);
        CHECK(notes.size() == golden.notes.size());
        for (const auto& note : golden.notes) CHECK(AnyContains(notes, note));
        // The body is a template already, and the rest stands: what will not
        // load is said by NoteCommandFile, and it says nothing.
        CHECK_FALSE(startup::TemplateCommandBody(*rewritten, "f.md"));
        std::vector<std::string> standing;
        startup::NoteCommandFile(*rewritten, "f.md", "", standing);
        CHECK(standing.empty());
        // Edited in the text: what comes before the sources, and the body,
        // are as written.
        const auto head = golden.old_text.find("sources:");
        CHECK(rewritten->substr(0, head) == golden.old_text.substr(0, head));
        CHECK(config::parse_frontmatter_markdown(*rewritten).body ==
              config::parse_frontmatter_markdown(golden.old_text).body);
        CHECK(rewritten->find("sh:") == std::string::npos);
        // A second run changes nothing.
        std::vector<std::string> again;
        CHECK_FALSE(startup::TemplateCommandSources(*rewritten, "f.md", "f.md.pre-migrate", again));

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

TEST_CASE("the source rewrite writes the documented template for each old form",
          "[config_migration][commands]") {
    const std::string head =
        "---\nargs: [a]\noptional: [o, p]\nsources:\n"
        "  j:\n    run: [\"x\"]\n    output: {type: json, fields: [f]}\n";
    const auto second = [&](const std::string& source) {
        const auto argvs = Argvs(head + "  s:\n    " + source + "\n---\n{{ s }}\n");
        return argvs.size() == 2 ? argvs[1] : std::vector<std::string>{"<unchanged>"};
    };
    CHECK(second("run: [\"{a}\", \"{1}\", \"{2}\", \"{args}\", \"{j}\", \"{output:j.f}\", \"{o}\", "
                 "\"-n{o}\", \"{o}{p}\", \"{a|json}\", \"{s}\", \"{0}\"]") ==
          std::vector<std::string>{"{{ a }}", "{{ positional.0 }}",
                                   "{{ default(positional.1, \"\") }}", "{{ args }}", "{{ j }}",
                                   "{{ output.j.f }}", "{{ o }}",
                                   "{% if o != \"\" %}-n{{ o }}{% endif %}",
                                   "{% if o != \"\" and p != \"\" %}{{ o }}{{ p }}{% endif %}",
                                   "{a|json}", "{s}", ""});
    // A script: each value once, those never empty first; a source's name,
    // which a script never saw, stays its text -- escaped, or an entry
    // would read it now.
    CHECK(second("sh: \"printf '%s' {a} \\\"{o}\\\" '{1}' {args} {a} {j} {0}\"") ==
          std::vector<std::string>{
              "/bin/sh", "-c",
              "printf '%s' \"$1\" \"$4\" ''\"$2\"'' \"$3\" \"$1\" {{ \"{\" }}j} \"\"", "--",
              "{{ a }}", "{{ positional.0 }}", "{{ args }}", "{{ o }}"});
    CHECK(second("sh: \"make summary\"") ==
          std::vector<std::string>{"/bin/sh", "-c", "make summary"});
    // An empty script ran nothing: the no-op, as an empty entry is left out.
    CHECK(second("sh: \"\"") == std::vector<std::string>{"/bin/sh", "-c", ":"});
    // A template already (a second run), and an entry with nothing to fill
    // in, are left alone.
    CHECK(second("run: [\"{{ a }}\", \"--n={{ o }}\", \"plain\"]") ==
          std::vector<std::string>{"<unchanged>"});
    // An entry written as a template already (a source rewritten by hand)
    // keeps its tags beside one rewritten; `{{a}}`, which the old syntax
    // filled in as {A}, is old text.
    CHECK(second("run: [\"{{ a }}\", \"{% if o %}-v{% endif %}\", \"{{a}}\", \"{a}\"]") ==
          std::vector<std::string>{"{{ a }}", "{% if o %}-v{% endif %}",
                                   "{{ \"{\" }}{{ a }}}", "{{ a }}"});
    // Text that does not compile is as likely a template's typo as old
    // literal text: it alone leaves a file be (NoteCommandFile reports it);
    // in a file in the old syntax it is the old text.
    CHECK(second("run: [echo, \"{{ a ) }}\"]") == std::vector<std::string>{"<unchanged>"});
    CHECK(second("run: [docker, inspect, --format, \"{{.Name}}\", \"{a}\"]") ==
          std::vector<std::string>{"docker", "inspect", "--format", "{{ \"{\" }}{.Name}}",
                                   "{{ a }}"});
}

TEST_CASE("what the source rewrite cannot keep is said, file by file",
          "[config_migration][commands]") {
    const auto notes_of = [](const std::string& text) {
        std::vector<std::string> notes;
        (void)startup::TemplateCommandSources(text, "f.md", "f.md.pre-migrate", notes);
        return notes;
    };
    using Catch::Matchers::ContainsSubstring;
    // An entry that may fill in nothing passed an empty argument; now it is
    // left out. One with text around it, or naming a required argument or an
    // optional, is not.
    auto notes = notes_of("---\nargs: [a]\noptional: [o]\nsources:\n  s:\n"
                          "    run: [printf, \"{2}\", \"\", \"x{2}\", \"{a}\", \"{o}\", \"{args}\", "
                          "\"{a}{0}\"]\n"
                          "  t:\n    run: [printf, \"{s}\", \"{output:s.f}\"]\n---\n{{ t }}\n");
    REQUIRE(notes.size() == 2);
    CHECK(notes[0] == "f.md: source 's': run entry 2 (\"{2}\"), 3 (\"\") passed an empty "
                      "argument where it filled in nothing; now such an entry is left out");
    // s is text: {output:s.f} named nothing, and stays its text.
    CHECK_THAT(notes[1], ContainsSubstring("f.md: source 't': run entry 2 (\"{s}\") passed"));

    // A script naming an optional ran nothing without it; a placeholder in
    // a quoted heredoc refused the script; one reading its own positional
    // parameters reads them in a new order.
    notes = notes_of("---\nargs: [a]\noptional: [o, p]\nsources:\n"
                     "  opt: {sh: \"printf '%s' {o}\"}\n"
                     "  two: {sh: \"printf '%s' {o} {p}\"}\n"
                     "  doc: {sh: \"cat <<'EOF'\\n{a}\\nEOF\\n\"}\n"
                     "  pos: {sh: \"shift; printf '%s' {a} \\\"$@\\\"\"}\n"
                     "  len: {sh: \"v=x; printf '%s' \\\"${#v}\\\" {a}\"}\n"
                     "---\n{{ opt }}\n");
    CHECK(notes.size() == 6);
    CHECK(AnyContains(notes, "f.md: source 'opt': with the optional argument 'o' not given it ran "
                             "nothing; now the script runs, that value empty"));
    CHECK(AnyContains(notes, "f.md: source 'two': with the optional argument 'p' not given"));
    CHECK(AnyContains(notes, "f.md: source 'two': an empty value among {o}, {p} is now left out "
                             "of its command line, and the ones after it move down a parameter"));
    CHECK(AnyContains(notes, "f.md: source 'doc': {a} in a quoted heredoc body (<<'...') refused "
                             "the script at every run; it is now the text {a}"));
    CHECK(AnyContains(notes, "f.md: source 'pos': the script reads or sets its own positional "
                             "parameters"));
    CHECK_FALSE(AnyContains(notes, "source 'len'"));   // ${#v} is a length

    // ${#1} reads $1; an entry kept as a template is said, either reading
    // of it being a guess.
    notes = notes_of("---\nargs: [a]\nsources:\n"
                     "  len: {sh: \"printf '%s' \\\"${#1}\\\" {a}\"}\n"
                     "  kept: {run: [echo, \"{{ a }}\", \"{a}\"]}\n---\n{{ len }}\n");
    CHECK(AnyContains(notes, "f.md: source 'len': the script reads or sets its own positional"));
    CHECK(AnyContains(notes, "f.md: source 'kept': run entry 2 (\"{{ a }}\") is taken as written "
                             "as a template already, and kept"));
}

TEST_CASE("the changed cases run as the notes say", "[config_migration][commands]") {
    std::vector<std::string> notes;
    const auto rewritten = startup::TemplateCommandSources(
        "---\noptional: [o]\nsources:\n"
        "  opt: {sh: \"printf '<%s>' {o}\"}\n"
        "  doc: {sh: \"cat <<'EOF'\\n{o}\\nEOF\\n\"}\n"
        "  gap: {run: [printf, \"[%s]\", \"{1}\", \"-\"]}\n"
        "---\n{{ opt }} {{ doc }} {{ gap }}\n",
        "f.md", "f.md.pre-migrate", notes);
    REQUIRE(rewritten);
    testing::CommandFixture fixture;
    testing::TempDir dir;
    std::ofstream(dir.path() / "changed.md") << *rewritten;
    commands::CommandRegistry registry;
    for (auto& command : commands_md::LoadCommands({{dir.path(), true}})) {
        registry.Register(std::move(command));
    }
    const auto result = Run(registry, fixture, "changed", {});
    CAPTURE(result.message, *rewritten);
    REQUIRE(result.status == commands::CommandResult::Status::kOk);
    // The old plugin refused the first two and ran printf [%s] "" -.
    CHECK(fixture.submitted_turns().front() == "<> {o} [-]\n");
}

TEST_CASE("the migration rewrites a config dir's sources in their text, and reports a "
          "project's", "[config_migration][commands]") {
    tools::PermissionModelRegistry models;
    testing::TempDir config;
    testing::TempDir project;
    const auto commands = config.path() / "commands";
    std::filesystem::create_directories(commands);
    // examples/commands/release-notes.md as it shipped: its comment stays.
    const auto notes_file = commands / "release-notes.md";
    std::ofstream(notes_file)
        << "---\ndescription: Draft release notes (pass the version)\nargs: [version]\n"
           "sources:\n  commits:\n    # Each git command on its own.\n"
           "    sh: \"tag=$(git describe --tags --abbrev=0) || exit 1; git log --oneline "
           "\\\"$tag\\\"..HEAD\"\n---\nDraft notes for {{ version }}:\n{{ commits }}\n";
    // A block scalar the text edit does not follow: the frontmatter written
    // out, its comment said to be lost.
    const auto block = commands / "block.md";
    std::ofstream(block) << "---\nargs: [a]  # the name\nsources:\n  s:\n    sh: |\n"
                            "      printf '%s' {a}\n---\n{{ s }}\n";
    const auto local = project.path() / ".minimal" / "commands" / "local.md";
    std::filesystem::create_directories(local.parent_path());
    const std::string local_text =
        "---\nsources:\n  s: {run: [echo, \"{1}\"]}\n---\n{{ s }}\n";
    std::ofstream(local) << local_text;
    // A script beside a run: loaded as neither: left, and said.
    std::ofstream(commands / "both.md")
        << "---\nsources:\n  s: {run: [echo], sh: \"echo\"}\n---\n{{ s }}\n";

    const auto report = startup::MigrateConfig(config.path(), models, false, project.path());
    CAPTURE(report.errors, report.notes);
    REQUIRE(report.errors.empty());
    CHECK(report.files.size() == 2);
    CHECK(common::ReadFile(notes_file).contents ==
          "---\ndescription: Draft release notes (pass the version)\nargs: [version]\n"
          "sources:\n  commits:\n    # Each git command on its own.\n"
          "    run: [\"/bin/sh\", \"-c\", \"tag=$(git describe --tags --abbrev=0) || exit 1; git "
          "log --oneline \\\"$tag\\\"..HEAD\"]\n---\nDraft notes for {{ version }}:\n"
          "{{ commits }}\n");
    CHECK(std::filesystem::exists(notes_file.string() + ".pre-migrate"));
    const auto written = config::parse_frontmatter_markdown(common::ReadFile(block).contents);
    CHECK(written.frontmatter["sources"]["s"]["run"].as<std::vector<std::string>>() ==
          std::vector<std::string>{"/bin/sh", "-c", "printf '%s' \"$1\"\n", "--", "{{ a }}"});
    CHECK(AnyContains(report.notes, "commands/block.md: its frontmatter comments were not "
                                    "carried over (see block.md.pre-migrate)"));
    // The project's file is said, never written.
    CHECK(common::ReadFile(local).contents == local_text);
    CHECK(AnyContains(report.notes, local.string() + ": its sources use the syntax before run: "
                                    "entries were templates"));
    CHECK(AnyContains(report.notes, "commands/both.md: source 's' key 'sh' is no longer read and "
                                    "the command does not load"));
    // Both rewritten load, and a second run changes nothing.
    CHECK(commands_md::LoadCommands({{commands, true}}).size() == 2);
    const auto again = startup::MigrateConfig(config.path(), models, false, project.path());
    CHECK(again.errors.empty());
    CHECK(again.files.empty());
}

TEST_CASE("a run: entry that does not compile is said, placed in the file",
          "[config_migration][commands]") {
    std::vector<std::string> notes;
    startup::NoteCommandFile("---\nsources:\n  s:\n    run: [echo, \"{{ x ) }}\"]\n---\n{{ s }}\n",
                             "f.md", " (x)", notes);
    REQUIRE(notes.size() == 1);
    CHECK_THAT(notes[0], Catch::Matchers::StartsWith("f.md:4:18: source 's' run entry 2 does not "
                                                     "compile as a template") &&
                             Catch::Matchers::EndsWith("fix it by hand (x)"));
}
