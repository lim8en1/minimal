// The examples in examples/ are documentation, which is exactly why they rot:
// nobody runs them, so a frontmatter schema change silently turns every file
// into a broken template that teaches the wrong shape. This test parses every
// example with the production parsers -- the same code a config dir goes
// through -- so drift fails here instead of shipping as bad advice.
//
// Scope is deliberately parse-level: agents through LoadAgentPresetFrontmatter
// (the load path, not just the YAML), skills through SkillRegistry::Load (the
// loaded/load_error diagnostics an operator would see), commands through
// ParseCommandFile. Resolution against a live providers.json is NOT tested --
// examples intentionally reference placeholder model refs.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "../../plugins/server/commands-md/commands_md.hpp"
#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/startup/command_body_migration.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "skill_registry.hpp"

using namespace minimal;

namespace {

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    REQUIRE(in);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Every .md file in a directory except the README (the READMEs are prose).
std::vector<std::filesystem::path> MdFiles(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".md" &&
            entry.path().stem() != "README") {
            files.push_back(entry.path());
        }
    }
    return files;
}

}  // namespace

TEST_CASE("every examples/agents preset parses through the production load path",
          "[examples][agent_preset]") {
    const std::filesystem::path agents_dir = std::filesystem::path(MINIMAL_EXAMPLES_DIR) / "agents";
    REQUIRE(std::filesystem::exists(agents_dir));

    const auto files = MdFiles(agents_dir);
    REQUIRE(files.size() >= 5);

    for (const auto& path : files) {
        SECTION(path.filename().string()) {
            agent::AgentPresetFrontmatter preset;
            REQUIRE_NOTHROW(preset = agent::LoadAgentPresetFrontmatter(path));
            // The file stem is the address (`--agent research`); a preset whose
            // display name drifts from it would resolve under a name the docs
            // never mention.
            CHECK(preset.name == path.stem().string());
            CHECK(!preset.body.empty());
            CHECK(!preset.description.empty());
            // The zero-tools example is meaningful only while the field stays
            // genuinely absent -- a defaulted empty list would weaken the
            // fail-closed story it demonstrates.
            if (preset.name == "writer") {
                CHECK(preset.plugins.empty());
            }
        }
    }
}

TEST_CASE("every examples/skills skill loads through SkillRegistry", "[examples][skills]") {
    const std::filesystem::path skills_dir =
        std::filesystem::path(MINIMAL_EXAMPLES_DIR) / "skills";
    REQUIRE(std::filesystem::exists(skills_dir));

    // Skills are discovered as <config>/skills/<name>/SKILL.md, so the
    // examples are copied into a temp config dir verbatim and loaded the way
    // the server would -- frontmatter-only scan plus the loaded/load_error
    // diagnostics, not a hand-rolled YAML check.
    testing::TempDir config;
    std::size_t copied = 0;
    for (const auto& entry : std::filesystem::directory_iterator(skills_dir)) {
        if (entry.is_directory() &&
            std::filesystem::exists(entry.path() / "SKILL.md")) {
            std::filesystem::create_directories(config.path() / "skills" / entry.path().filename());
            std::filesystem::copy_file(entry.path() / "SKILL.md",
                                       config.path() / "skills" / entry.path().filename() /
                                           "SKILL.md");
            ++copied;
        }
    }
    REQUIRE(copied >= 3);

    const auto skills = skills::SkillRegistry::Load(config.path());
    REQUIRE(skills.All().size() == copied);
    for (const auto& skill : skills.All()) {
        INFO("skill '" << skill.name << "': " << skill.load_error);
        CHECK(skill.loaded);
        CHECK(skill.load_error.empty());
        CHECK(!skill.description.empty());
        // The directory name is the identity; a frontmatter name that
        // disagrees is a load error the copy step would surface.
        CHECK(skills.LoadBody(skill.name).has_value());
    }
}

TEST_CASE("every examples/commands file parses through ParseCommandFile", "[examples][commands]") {
    const std::filesystem::path commands_dir =
        std::filesystem::path(MINIMAL_EXAMPLES_DIR) / "commands";
    REQUIRE(std::filesystem::exists(commands_dir));

    const auto files = MdFiles(commands_dir);
    REQUIRE(files.size() >= 5);

    for (const auto& path : files) {
        SECTION(path.filename().string()) {
            // trusted=true: these are templates for the operator's own config
            // dir, the path where no per-run confirmation applies.
            commands_md::MdCommandSpec spec;
            REQUIRE_NOTHROW(spec = commands_md::ParseCommandFile(path, true));
            CHECK(spec.name == path.stem().string());
            CHECK(!spec.summary.empty());
            // A body in the placeholder syntax before templates would parse
            // too (single braces are text) and teach what no longer renders.
            CHECK_FALSE(startup::TemplateCommandBody(ReadFile(path), path.string()));
            // And sources in the syntax before run: entries were templates.
            std::vector<std::string> notes;
            CHECK_FALSE(startup::TemplateCommandSources(ReadFile(path), path.string(),
                                                        path.string(), notes));
            startup::NoteCommandFile(ReadFile(path), path.string(), "", notes);
            CHECK(notes.empty());
            // The per-turn override example must actually carry both
            // overrides, or its README row is teaching a no-op.
            if (spec.name == "agent-override") {
                CHECK(!spec.agent.empty());
                CHECK(!spec.model.empty());
            }
        }
    }
}

TEST_CASE("examples/prompts fragments are parseable markdown with non-empty bodies",
          "[examples][prompts]") {
    const std::filesystem::path prompts_dir =
        std::filesystem::path(MINIMAL_EXAMPLES_DIR) / "prompts";
    REQUIRE(std::filesystem::exists(prompts_dir));

    const auto files = MdFiles(prompts_dir);
    REQUIRE(files.size() >= 2);

    for (const auto& path : files) {
        SECTION(path.filename().string()) {
            config::ParsedFrontmatter parsed;
            // A frontmatter block opened but never closed is the one parse
            // error here; the registry strips frontmatter and takes the body.
            REQUIRE_NOTHROW(parsed = config::parse_frontmatter_markdown(ReadFile(path)));
            CHECK(!parsed.body.empty());
        }
    }
}

TEST_CASE("the example prompts say what their consumers need", "[examples][prompts]") {
    // Only a preset's body reaches the model: packages named only in its
    // frontmatter are packages the prompt cannot point at. (reference.md's
    // body is a placeholder; the two that work in Python name theirs.)
    const std::filesystem::path root = MINIMAL_EXAMPLES_DIR;
    for (const char* name : {"data-analyst.md", "ctf.md"}) {
        const auto path = root / "agents" / name;
        const auto preset = agent::LoadAgentPresetFrontmatter(path);
        INFO(name);
        const auto entry = preset.plugins.find("tools-python");
        REQUIRE(entry != preset.plugins.end());
        const nlohmann::json* python = &entry->second.options;
        REQUIRE(python->contains("packages"));
        for (const auto& package : python->at("packages")) {
            INFO(path.filename().string() << ": " << package.get<std::string>());
            CHECK(preset.body.find(package.get<std::string>()) != std::string::npos);
        }
    }
    // A compaction prompt goes out on the session's own request, tools and
    // all: one that never says "reply in text, call no tool" may get a tool
    // call back, and a summary-less compaction never succeeds.
    auto flat = [](std::string text) {
        std::replace(text.begin(), text.end(), '\n', ' ');
        return text;
    };
    const std::string compression = flat(ReadFile(root / "prompts" / "terse-compression.md"));
    CHECK(compression.find("Reply with the brief as plain text. Do not call any tool") !=
          std::string::npos);
    CHECK(compression.find("stay in context verbatim right after this brief") !=
          std::string::npos);
    // The subagent prefix is read verbatim (no frontmatter), and a child
    // that ends through a tool answers through it, not its final message.
    const std::string subagent = flat(ReadFile(root / "prompts" / "terse-subagent.md"));
    CHECK(subagent.rfind("---", 0) != 0);
    CHECK(subagent.find("or what you submit when your preset answers through a tool") !=
          std::string::npos);
    CHECK(subagent.find("no tool calls") == std::string::npos);
    // A project-local copy only narrows: the README must not offer it as the
    // same preset.
    const std::string readme = flat(ReadFile(root / "agents" / "README.md"));
    CHECK(readme.find("it may only narrow the operator's rules") != std::string::npos);
}

TEST_CASE("the READMEs' cross-references name files that exist", "[examples][docs]") {
    // The examples READMEs teach by pointing ("pairs with agents/data-analyst.md",
    // "compression_prompt: terse-compression"). A renamed example leaves the
    // advice dangling; these checks pin the pairings the prose promises.
    const std::filesystem::path root = MINIMAL_EXAMPLES_DIR;

    std::set<std::string> agent_names;
    for (const auto& path : MdFiles(root / "agents")) agent_names.insert(path.stem().string());
    CHECK(agent_names.count("data-analyst") == 1);
    CHECK(agent_names.count("ctf") == 1);
    CHECK(agent_names.count("reviewer") == 1);

    CHECK(std::filesystem::exists(root / "prompts" / "terse-compression.md"));
    CHECK(std::filesystem::exists(root / "prompts" / "terse-subagent.md"));
    CHECK(std::filesystem::exists(root / "commands" / "agent-override.md"));

    for (const char* dir : {"repo-etiquette", "eda-checklist", "ctf-triage"}) {
        CHECK(std::filesystem::exists(root / "skills" / dir / "SKILL.md"));
    }
}
