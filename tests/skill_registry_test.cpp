#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>
#include <unistd.h>

#include "minimal/common/policy.hpp"
#include "minimal/config/project_trust.hpp"
#include "../plugins/server/skills/policy.hpp"
#include "skill_registry.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::config;
using namespace minimal::skills;

namespace {

// A throwaway config directory. Every test writes its skills/ tree fresh. The
// directory is unique per process: catch_discover_tests runs every TEST_CASE as
// its own ctest entry, so a fixed path would be wiped out from under a
// concurrent run of this very file (ctest -j).
struct TempConfigDir {
    testing::TempDir tempdir;
    std::filesystem::path dir = tempdir.path();

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }
};

std::optional<SkillMeta> FindSkill(const SkillRegistry& registry, const std::string& name) {
    return registry.Find(name);
}

}  // namespace

TEST_CASE("a valid skill loads with frontmatter resident and body lazy", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/git-release/SKILL.md",
                 "---\n"
                 "name: git-release\n"
                 "description: Cut a release.\n"
                 "---\n"
                 "Bump the version, tag, publish.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 1);
    const SkillMeta meta = registry.All().front();
    CHECK(meta.name == "git-release");
    CHECK(meta.description == "Cut a release.");
    CHECK(meta.loaded);
    CHECK(meta.load_error.empty());
    CHECK(meta.body_path == config.dir / "skills" / "git-release" / "SKILL.md");

    const auto body = registry.LoadBody("git-release");
    REQUIRE(body.has_value());
    CHECK(*body == "Bump the version, tag, publish.\n");
}

TEST_CASE("bodies are read at invocation, not at load time", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: d.\n---\nOriginal body.\n");

    SkillRegistry registry = SkillRegistry::Load(config.dir);

    // Rewrite the body AFTER loading. A lazy reader sees the new content; an
    // eager one (or a cached one) would not.
    config.Write("skills/alpha/SKILL.md", "---\ndescription: d.\n---\nReplaced body.\n");

    const auto body = registry.LoadBody("alpha");
    REQUIRE(body.has_value());
    CHECK(*body == "Replaced body.\n");
}

TEST_CASE("a directory without SKILL.md is recorded as not loaded", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/broken/README.md", "no skill file here\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 1);
    const auto meta = FindSkill(registry, "broken");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "no SKILL.md in directory");
    CHECK_FALSE(registry.LoadBody("broken").has_value());
}

TEST_CASE("a skill directory named like an access selector is reserved", "[skill_registry]") {
    // Regression: `*` and `@learned` loaded as skills, and the selector of
    // the same name governed them instead of their own entry.
    TempConfigDir config;
    for (const char* name : {"*", "@learned", "@x"}) {
        config.Write(std::filesystem::path("skills") / name / "SKILL.md",
                     "---\ndescription: A skill.\n---\nbody\n");
    }
    config.Write("skills/fine/SKILL.md", "---\ndescription: A skill.\n---\nbody\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    for (const char* name : {"*", "@learned", "@x"}) {
        const auto meta = FindSkill(registry, name);
        REQUIRE(meta.has_value());
        CHECK_FALSE(meta->loaded);
        CHECK(meta->load_error.starts_with("the name is reserved"));
    }
    CHECK(FindSkill(registry, "fine")->loaded);
}

TEST_CASE("a stray file directly under skills/ is recorded as not loaded", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/stray.txt", "---\ndescription: not a directory\n---\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 1);
    const auto meta = FindSkill(registry, "stray.txt");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "expected a skill directory containing SKILL.md, found a file");
    // Its name is still taken, and where its SKILL.md would be is known: a
    // writer asking SkillNames gets a path, never an empty one.
    CHECK(meta->body_path == config.dir / "skills" / "stray.txt" / "SKILL.md");
}

TEST_CASE("an oversized SKILL.md is recorded as not loaded, never parsed",
          "[skill_registry][invariant]") {
    // skills/ is UNTRUSTED, project-local content walked the same way
    // agents/ is, and a `preload` skill's body is inlined verbatim into
    // the system prompt on every session start -- an oversized file is not
    // just a slow parse, it is unbounded prompt content. Refused by size
    // before the frontmatter parser ever runs, and said as a size: it is no
    // permissions problem.
    TempConfigDir config;
    config.Write("skills/huge/SKILL.md",
                 "---\nname: huge\ndescription: d.\n---\n" + std::string(2 << 20, 'x'));

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "huge");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "SKILL.md is over 1024 KiB");
}

TEST_CASE("a skill that cannot load says why as itself: a link to nothing, a control "
          "character, a skills/ that is a file",
          "[skill_registry][regression]") {
    // A dangling link read as "found a file" or "no SKILL.md"; a directory
    // name with a newline added lines to the listing; a skills/ that is a
    // file was an empty registry, no skills configured.
    TempConfigDir config;
    std::filesystem::create_directories(config.dir / "skills" / "half");
    std::filesystem::create_symlink("nowhere", config.dir / "skills" / "gone");
    std::filesystem::create_symlink("nowhere.md", config.dir / "skills" / "half" / "SKILL.md");
    config.Write("skills/x\n- injected/SKILL.md", "---\ndescription: d\n---\nB\n");

    const auto registry = SkillRegistry::Load(config.dir);
    CHECK(FindSkill(registry, "gone")->load_error == "the skill directory is a link to nothing");
    CHECK(FindSkill(registry, "half")->load_error == "SKILL.md is a link to nothing");
    const auto folded = FindSkill(registry, "x - injected");
    REQUIRE(folded.has_value());
    CHECK_FALSE(folded->loaded);
    CHECK(folded->load_error == "the directory name holds a control character");
    // A name that is no UTF-8 at all is said as that, not as a control --
    // where the file system takes such a name (APFS refuses one).
    std::error_code latin1_ec;
    std::filesystem::create_directory(config.dir / "skills" / "caf\xe9", latin1_ec);
    if (!latin1_ec) {
        config.Write("skills/caf\xe9/SKILL.md", "---\ndescription: d\n---\nB\n");
        bool latin1 = false;
        for (const auto& meta : registry.All()) {
            if (meta.load_error == "the directory name is not valid UTF-8") latin1 = true;
        }
        CHECK(latin1);
    }

    const auto elsewhere = config.dir / "elsewhere";
    std::filesystem::create_directories(elsewhere);
    std::ofstream(elsewhere / "skills") << "not a directory\n";
    CHECK_THAT(SkillRegistry::Load(elsewhere).scan_error(),
               Catch::Matchers::ContainsSubstring("is not a directory"));
    // ...and a skills/ that links to nothing is no "no skills configured".
    const auto linked = config.dir / "linked";
    std::filesystem::create_directories(linked);
    std::filesystem::create_symlink("nowhere", linked / "skills");
    CHECK_THAT(SkillRegistry::Load(linked).scan_error(),
               Catch::Matchers::ContainsSubstring("is a link to nothing"));
}

TEST_CASE("an unterminated frontmatter block is recorded with the parse error", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/broken/SKILL.md", "---\nname: broken\ndescription: d.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "broken");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error.rfind("frontmatter parse error:", 0) == 0);
}

TEST_CASE("a SKILL.md with no frontmatter block is recorded as not loaded", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/broken/SKILL.md", "Just a body, no metadata.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "broken");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "missing frontmatter block");
}

TEST_CASE("a missing description is recorded as not loaded", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/broken/SKILL.md", "---\nname: broken\n---\nBody.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "broken");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "missing required frontmatter field: description");
}

TEST_CASE("a frontmatter name that disagrees with the directory is recorded as not loaded",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md",
                 "---\nname: beta\ndescription: d.\n---\nBody.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    // The DIRECTORY name stays the identity, even for a failed entry.
    const auto meta = FindSkill(registry, "alpha");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "frontmatter name 'beta' does not match 'alpha'");
    CHECK_FALSE(FindSkill(registry, "beta").has_value());
}

TEST_CASE("a frontmatter name matching the directory is accepted", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\nname: alpha\ndescription: d.\n---\nBody.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "alpha");
    REQUIRE(meta.has_value());
    CHECK(meta->loaded);
}

TEST_CASE("a missing skills directory yields an empty registry", "[skill_registry]") {
    TempConfigDir config;  // no skills/ written at all

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    CHECK(registry.All().empty());
    CHECK_FALSE(FindSkill(registry, "anything").has_value());
}

TEST_CASE("entries are sorted by name regardless of directory iteration order", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/zeta/SKILL.md", "---\ndescription: z.\n---\nZ.\n");
    config.Write("skills/alpha/SKILL.md", "---\ndescription: a.\n---\nA.\n");
    config.Write("skills/mid/SKILL.md", "---\ndescription: m.\n---\nM.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 3);
    CHECK(registry.All()[0].name == "alpha");
    CHECK(registry.All()[1].name == "mid");
    CHECK(registry.All()[2].name == "zeta");
}

TEST_CASE("one broken skill does not affect its healthy siblings", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: a.\n---\nA body.\n");
    config.Write("skills/broken/SKILL.md", "no frontmatter\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 2);
    const auto alpha = FindSkill(registry, "alpha");
    REQUIRE(alpha.has_value());
    CHECK(alpha->loaded);
    const auto body = registry.LoadBody("alpha");
    REQUIRE(body.has_value());
    CHECK(*body == "A body.\n");

    const auto broken = FindSkill(registry, "broken");
    REQUIRE(broken.has_value());
    CHECK_FALSE(broken->loaded);
}

TEST_CASE("Find returns null for unknown names and LoadBody follows suit", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: a.\n---\nA body.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    CHECK_FALSE(FindSkill(registry, "nope").has_value());
    CHECK_FALSE(registry.LoadBody("nope").has_value());
}

// --- diagnostics that used to mislead ---------------------------------------

TEST_CASE("dotfiles under skills/ are skipped, not reported as broken skills",
          "[skill_registry]") {
    // .DS_Store appears the moment anyone opens the config directory in Finder.
    // Reporting it as a failed skill made the startup listing complain on
    // essentially every macOS machine, and a check that always complains is one
    // nobody reads. A non-dot stray still gets its error (tested above): that is
    // a real mistake worth naming.
    TempConfigDir config;
    config.Write("skills/good/SKILL.md", "---\nname: good\ndescription: Fine.\n---\nBody\n");
    config.Write("skills/.DS_Store", "binary junk");
    config.Write("skills/.hidden/SKILL.md", "---\nname: .hidden\ndescription: d\n---\nB\n");

    const auto registry = SkillRegistry::Load(config.dir);

    REQUIRE(registry.All().size() == 1);
    CHECK(registry.All().front().name == "good");
    CHECK(registry.scan_error().empty());
}

TEST_CASE("an unreadable skills/ is distinguishable from an absent one", "[skill_registry]") {
    // Both yield an empty registry, so without scan_error() a permissions
    // problem is indistinguishable from "skills are simply not configured" --
    // and the operator gets no signal at all.
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\nname: alpha\ndescription: d\n---\nB\n");
    std::filesystem::permissions(config.dir / "skills", std::filesystem::perms::none);

    const auto registry = SkillRegistry::Load(config.dir);
    const std::string error = registry.scan_error();
    const bool empty_while_unreadable = registry.All().empty();

    std::filesystem::permissions(config.dir / "skills", std::filesystem::perms::owner_all);

    CHECK(empty_while_unreadable);
    CHECK_FALSE(error.empty());
    // Fixing the permissions is a rescan: no mtime moved, the mode did.
    CHECK(registry.All().size() == 1);
    CHECK(registry.scan_error().empty());

    // The absent case must stay silent, or the common "no skills configured"
    // state raises a warning on every start. A sibling directory with no
    // skills/ -- not a second TempConfigDir, which shares this one's arena path.
    const auto without_skills = config.dir / "elsewhere";
    std::filesystem::create_directories(without_skills);
    CHECK(SkillRegistry::Load(without_skills).scan_error().empty());
    CHECK(SkillRegistry::Load(without_skills).All().empty());
}

TEST_CASE("an unreadable SKILL.md names the read failure, not frontmatter",
          "[skill_registry]") {
    // Swallowing the read error produced an empty string, which then failed the
    // frontmatter check -- sending the operator, and via SkillTool the model, to
    // fix frontmatter that was never the problem.
    TempConfigDir config;
    config.Write("skills/locked/SKILL.md", "---\nname: locked\ndescription: d\n---\nBody\n");
    std::filesystem::permissions(config.dir / "skills/locked/SKILL.md",
                                 std::filesystem::perms::none);

    const auto registry = SkillRegistry::Load(config.dir);
    const auto meta = FindSkill(registry, "locked");
    std::string error = !meta ? "" : meta->load_error;

    std::filesystem::permissions(config.dir / "skills/locked/SKILL.md",
                                 std::filesystem::perms::owner_all);

    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(error.find("could not be read") != std::string::npos);
    CHECK(error.find("frontmatter") == std::string::npos);
}

TEST_CASE("a non-scalar frontmatter name is an error, not a silent skip", "[skill_registry]") {
    // The name check exists so allowed_skills, the listing, and the file cannot
    // name a skill three different ways. Skipping it for a malformed name
    // disabled the check in exactly the case it should fire.
    TempConfigDir config;
    config.Write("skills/weird/SKILL.md", "---\nname:\n  - a\n  - b\ndescription: d\n---\nBody\n");

    const auto registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "weird");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error.find("must be a string") != std::string::npos);
}

TEST_CASE("a multi-line description is folded to one line", "[skill_registry]") {
    // The description becomes one bullet in the system prompt. Embedded newlines
    // would break that structure inside the cached prefix.
    TempConfigDir config;
    config.Write("skills/multi/SKILL.md",
                 "---\nname: multi\ndescription: |\n  Line one.\n  Line two.\n---\nBody\n");

    const auto registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "multi");
    REQUIRE(meta.has_value());
    CHECK(meta->loaded);
    CHECK(meta->description == "Line one. Line two.");

}

TEST_CASE("a whitespace-only description is no description at all", "[skill_registry]") {
    // Folding runs before the emptiness check, so "   " must not slip through as
    // a valid description that renders an empty bullet.
    TempConfigDir config;
    config.Write("skills/blank/SKILL.md",
                 "---\nname: blank\ndescription: \"   \"\n---\nBody\n");

    const auto registry = SkillRegistry::Load(config.dir);

    const auto meta = FindSkill(registry, "blank");
    REQUIRE(meta.has_value());  // Find reports unloaded entries too, with a reason
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error.find("description") != std::string::npos);
}

// --- project-local overlay -----------------------------------------------------

TEST_CASE("an empty project root degenerates to the global view", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: a.\n---\nA body.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    CHECK(registry.AllFor({}).size() == registry.All().size());
    CHECK(registry.FindFor({}, "alpha").has_value());
    CHECK(!registry.FindFor({}, "beta").has_value());
}

TEST_CASE("a project skill is discovered and shadows a global one of the same name",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: global.\n---\nGlobal body.\n");
    config.Write("skills/only-global/SKILL.md", "---\ndescription: g.\n---\nG.\n");
    // proj carries a .git marker, making it a project root for the walk.
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/alpha/SKILL.md", "---\ndescription: project.\n---\nProject body.\n");
    config.Write("proj/.minimal/skills/beta/SKILL.md", "---\ndescription: b.\n---\nB body.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    // Discovery canonicalizes the root (weakly_canonical), so the scanned
    // candidates carry canonical paths -- the comparison must use them too.
    const auto project_root = std::filesystem::weakly_canonical(config.dir / "proj");

    const auto all = registry.AllFor(project_root);
    REQUIRE(all.size() == 3);  // alpha shadowed in place, beta added

    const auto alpha = registry.FindFor(project_root, "alpha");
    REQUIRE(alpha.has_value());
    CHECK(alpha->loaded);
    CHECK(alpha->body_path == project_root / ".minimal" / "skills" / "alpha" / "SKILL.md");
    const auto body = registry.LoadBodyFor(project_root, "alpha");
    REQUIRE(body.has_value());
    CHECK(*body == "Project body.\n");

    // The global view is untouched by the overlay: Find (not FindFor) still
    // sees the global alpha, and the project-only beta is invisible to it.
    CHECK(registry.Find("alpha")->body_path == config.dir / "skills" / "alpha" / "SKILL.md");
    CHECK(!registry.Find("beta").has_value());
    CHECK(registry.FindFor(project_root, "only-global").has_value());
}

TEST_CASE("skill directories are honored along the ancestor walk up to the git root",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/top/SKILL.md", "---\ndescription: t.\n---\nT.\n");
    config.Write("proj/sub/.minimal/skills/deep/SKILL.md", "---\ndescription: d.\n---\nD.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    // A session rooted at proj/sub sees both: its own, and the worktree root's.
    const auto all = registry.AllFor(config.dir / "proj" / "sub");
    REQUIRE(all.size() == 2);
    CHECK(all[0].name == "deep");
    CHECK(all[1].name == "top");
    CHECK(registry.LoadBodyFor(config.dir / "proj" / "sub", "top").has_value());
}

TEST_CASE("without a git root only the project root itself is searched", "[skill_registry]") {
    TempConfigDir config;
    // No .git anywhere in the arena: plain must not reach into its siblings or
    // ancestors, whatever they are.
    config.Write("plain/.minimal/skills/mine/SKILL.md", "---\ndescription: m.\n---\nM.\n");
    config.Write("outer/.minimal/skills/theirs/SKILL.md", "---\ndescription: t.\n---\nT.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    const auto all = registry.AllFor(config.dir / "plain");
    REQUIRE(all.size() == 1);
    CHECK(all.front().name == "mine");
    CHECK(!registry.FindFor(config.dir / "plain", "theirs").has_value());
}

TEST_CASE("the Claude-compatible overlay directories load", "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.claude/skills/from-claude/SKILL.md",
                 "---\ndescription: c.\n---\nC.\n");
    config.Write("proj/.agents/skills/from-agents/SKILL.md",
                 "---\ndescription: a.\n---\nA.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto project_root = config.dir / "proj";

    const auto all = registry.AllFor(project_root);
    REQUIRE(all.size() == 2);
    CHECK(all[0].name == "from-agents");
    CHECK(all[1].name == "from-claude");
    CHECK(registry.LoadBodyFor(project_root, "from-claude").has_value());
}

TEST_CASE("the trust prompt counts project skills by their shape, each name once",
          "[skill_registry]") {
    // The count runs before trust, so it stats and never reads: it follows
    // the overlay's walk and name rules, and counts a name whose nearest
    // entry looks like a skill.
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/dupe/SKILL.md", "---\ndescription: m.\n---\nM.\n");
    config.Write("proj/.claude/skills/dupe/SKILL.md", "---\ndescription: c.\n---\nC.\n");
    config.Write("proj/.agents/skills/other/SKILL.md", "---\ndescription: o.\n---\nO.\n");
    config.Write("proj/.claude/skills/.hidden/SKILL.md", "---\ndescription: h.\n---\nH.\n");
    config.Write("proj/.claude/skills/stray.md", "not a skill directory\n");
    config.Write("proj/.claude/skills/no-skill-file/README.md", "nothing to load\n");
    config.Write("proj/.claude/skills/huge/SKILL.md",
                 std::string(common::kMaxConfigFileBytes + 1, 'x'));
    // A nearer entry that is no skill takes the name, as it does for a
    // session: the farther valid skill is hidden and not counted.
    config.Write("proj/.minimal/skills/hidden-by-near/README.md", "no SKILL.md\n");
    config.Write("proj/.claude/skills/hidden-by-near/SKILL.md", "---\ndescription: x.\n---\nX.\n");
    CHECK(CountProjectSkills(config.dir / "proj") == 2);

    // The trade-off of not parsing: frontmatter that would fail to load
    // still counts.
    config.Write("proj/.claude/skills/broken/SKILL.md", "no frontmatter\n");
    CHECK(CountProjectSkills(config.dir / "proj") == 3);
    // A reserved name never loads, so it is not counted.
    config.Write("proj/.claude/skills/@learned/SKILL.md", "---\ndescription: r.\n---\nR.\n");
    CHECK(CountProjectSkills(config.dir / "proj") == 3);

    CHECK(CountProjectSkills(config.dir / "elsewhere") == 0);
}

TEST_CASE("within a project the nearest directory wins on a name collision",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/dupe/SKILL.md", "---\ndescription: root.\n---\nRoot body.\n");
    config.Write("proj/sub/.minimal/skills/dupe/SKILL.md", "---\ndescription: sub.\n---\nSub body.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    // A session at proj/sub: its OWN dupe is nearer in the walk, so it wins
    // over the worktree root's -- the same nearest-first rule that decides
    // project-over-global.
    const auto body = registry.LoadBodyFor(config.dir / "proj" / "sub", "dupe");
    REQUIRE(body.has_value());
    CHECK(*body == "Sub body.\n");
}

TEST_CASE("a broken project skill surfaces its reason like a global one", "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/broken/README.md", "no skill file here\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto project_root = config.dir / "proj";

    const auto meta = registry.FindFor(project_root, "broken");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->loaded);
    CHECK(meta->load_error == "no SKILL.md in directory");
    CHECK_FALSE(registry.LoadBodyFor(project_root, "broken").has_value());
}

TEST_CASE("an untrusted project's skills are not visible until trusted",
          "[skill_registry][trust]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills/local/SKILL.md", "---\ndescription: project.\n---\nBody.\n");
    SkillRegistry registry = SkillRegistry::Load(config.dir);
    ProjectTrust trust(config.dir / "trusted.json", ProjectLocalMode::kTrusted);
    registry.SetProjectTrust(&trust);
    const auto root = std::filesystem::weakly_canonical(config.dir / "proj");

    CHECK(!registry.FindFor(root, "local").has_value());
    CHECK(registry.AllFor(root).empty());
    std::string error;
    REQUIRE(trust.Trust(root, error));
    REQUIRE(registry.FindFor(root, "local").has_value());
    REQUIRE(trust.Decline(root, error));
    CHECK(!registry.FindFor(root, "local").has_value());
    CHECK_FALSE(registry.LoadBodyFor(root, "local").has_value());
}

// --- learned skills and rescans -------------------------------------------------

TEST_CASE("frontmatter learned: true marks a learned skill; a malformed flag fails it",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/taught/SKILL.md", "---\ndescription: t.\nlearned: true\n---\nT.\n");
    config.Write("skills/curated/SKILL.md", "---\ndescription: c.\n---\nC.\n");
    config.Write("skills/odd/SKILL.md", "---\ndescription: o.\nlearned: maybe\n---\nO.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);

    CHECK(FindSkill(registry, "taught")->learned);
    CHECK_FALSE(FindSkill(registry, "curated")->learned);
    const auto odd = FindSkill(registry, "odd");
    REQUIRE(odd.has_value());
    CHECK_FALSE(odd->loaded);
    CHECK(odd->load_error == "frontmatter field 'learned' must be true or false");
}

TEST_CASE("learned: true counts only where memory writes skills", "[skill_registry]") {
    // A repository can ship a skill anywhere it likes and claim it was
    // learned, which `@learned: allow` would load unasked. Memory writes only
    // to the global skills/ and a project's .minimal/skills/.
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("skills/global-taught/SKILL.md", "---\ndescription: g.\nlearned: true\n---\nG.\n");
    config.Write("proj/.minimal/skills/project-taught/SKILL.md",
                 "---\ndescription: p.\nlearned: true\n---\nP.\n");
    config.Write("proj/.claude/skills/claims-claude/SKILL.md",
                 "---\ndescription: c.\nlearned: true\n---\nC.\n");
    config.Write("proj/.agents/skills/claims-agents/SKILL.md",
                 "---\ndescription: a.\nlearned: true\n---\nA.\n");
    // A subdirectory's .minimal/ is not where memory writes: the worktree
    // root's is.
    config.Write("proj/sub/.minimal/skills/claims-sub/SKILL.md",
                 "---\ndescription: s.\nlearned: true\n---\nS.\n");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto project_root = config.dir / "proj" / "sub";
    const auto learned = [&](const std::string& name) {
        const auto meta = registry.FindFor(project_root, name);
        REQUIRE(meta.has_value());
        CHECK(meta->loaded);
        return meta->learned;
    };
    CHECK(learned("global-taught"));
    CHECK(learned("project-taught"));
    CHECK_FALSE(learned("claims-claude"));
    CHECK_FALSE(learned("claims-agents"));
    CHECK_FALSE(learned("claims-sub"));
}

TEST_CASE("a skill saved while the server runs is found without a reload", "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto root = std::filesystem::weakly_canonical(config.dir / "proj");
    REQUIRE(registry.AllFor(root).empty());  // caches the empty view

    // Global: skills/ did not exist at Load.
    config.Write("skills/global-new/SKILL.md", "---\ndescription: g.\n---\nG.\n");
    CHECK(registry.Find("global-new").has_value());
    // Project: the save creates .minimal/skills/ itself.
    config.Write("proj/.minimal/skills/project-new/SKILL.md",
                 "---\ndescription: p.\nlearned: true\n---\nP.\n");
    const auto found = registry.FindFor(root, "project-new");
    REQUIRE(found.has_value());
    CHECK(found->learned);
    CHECK(registry.AllFor(root).size() == 2);
}

TEST_CASE("an edited SKILL.md is rescanned: promoting a learned skill clears the flag",
          "[skill_registry]") {
    TempConfigDir config;
    const auto path = std::filesystem::path("skills/taught/SKILL.md");
    config.Write(path, "---\ndescription: t.\nlearned: true\n---\nT.\n");
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    REQUIRE(FindSkill(registry, "taught")->learned);

    config.Write(path, "---\ndescription: now curated.\n---\nT.\n");
    // Same-second rewrites must not hide behind a coarse mtime.
    std::filesystem::last_write_time(config.dir / path,
                                     std::filesystem::last_write_time(config.dir / path) +
                                         std::chrono::seconds(2));
    const auto meta = FindSkill(registry, "taught");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->learned);
    CHECK(meta->description == "now curated.");
}

TEST_CASE("an edit within one mtime tick is a rescan when the size moved", "[skill_registry]") {
    // A coarse mtime (or a restore that keeps it) left the old metadata
    // cached; the stamp records the size too.
    TempConfigDir config;
    const auto path = std::filesystem::path("skills/taught/SKILL.md");
    config.Write(path, "---\ndescription: t.\nlearned: true\n---\nT.\n");
    const auto mtime = std::filesystem::last_write_time(config.dir / path);
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    REQUIRE(FindSkill(registry, "taught")->learned);

    config.Write(path, "---\ndescription: now curated.\n---\nT.\n");
    std::filesystem::last_write_time(config.dir / path, mtime);
    const auto meta = FindSkill(registry, "taught");
    REQUIRE(meta.has_value());
    CHECK_FALSE(meta->learned);
}

TEST_CASE("a candidate that cannot be stat'ed says so, not that the layout is wrong",
          "[skill_registry]") {
    // Regression: an ELOOP entry read "found a file", an EACCES directory "no
    // SKILL.md" -- both sending the operator to fix a layout that was fine.
    TempConfigDir config;
    config.Write("skills/alpha/SKILL.md", "---\ndescription: d\n---\nB\n");
    std::filesystem::create_symlink("loop", config.dir / "skills/loop");
    std::filesystem::create_directories(config.dir / "skills/locked/inner");
    std::filesystem::permissions(config.dir / "skills/locked", std::filesystem::perms::none);

    const auto registry = SkillRegistry::Load(config.dir);
    const auto loop = FindSkill(registry, "loop");
    const auto locked = FindSkill(registry, "locked");
    std::filesystem::permissions(config.dir / "skills/locked", std::filesystem::perms::owner_all);

    REQUIRE(loop.has_value());
    CHECK_FALSE(loop->loaded);
    CHECK(loop->load_error.find("cannot stat") != std::string::npos);
    REQUIRE(locked.has_value());
    CHECK_FALSE(locked->loaded);
    CHECK(locked->load_error.find("cannot stat SKILL.md") != std::string::npos);
    CHECK(FindSkill(registry, "alpha")->loaded);
}

TEST_CASE("fixing a SKILL.md's permissions is a rescan, though no mtime moved",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/locked/SKILL.md", "---\ndescription: d\n---\nBody\n");
    const auto skill_md = config.dir / "skills/locked/SKILL.md";
    const auto mtime = std::filesystem::last_write_time(skill_md);
    std::filesystem::permissions(skill_md, std::filesystem::perms::none);
    const auto registry = SkillRegistry::Load(config.dir);
    const auto before = FindSkill(registry, "locked");

    std::filesystem::permissions(skill_md, std::filesystem::perms::owner_read |
                                               std::filesystem::perms::owner_write);
    const bool mtime_unchanged = std::filesystem::last_write_time(skill_md) == mtime;
    REQUIRE(mtime_unchanged);
    const auto after = FindSkill(registry, "locked");

    REQUIRE(before.has_value());
    CHECK_FALSE(before->loaded);
    REQUIRE(after.has_value());
    CHECK(after->loaded);
}

namespace {

class LineSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}
};

}  // namespace

TEST_CASE("a skill that breaks while the server runs is logged by the rescan",
          "[skill_registry]") {
    // Regression: only the registration-time scan was logged; a rescan's
    // broken skills had no reader but the skill tool.
    TempConfigDir config;
    config.Write("skills/good/SKILL.md", "---\ndescription: d\n---\nB\n");
    const auto registry = SkillRegistry::Load(config.dir);

    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    config.Write("skills/broken/SKILL.md", "no frontmatter\n");
    const auto all = registry.All();
    spdlog::set_default_logger(previous);

    CHECK(all.size() == 2);
    bool logged = false;
    for (const auto& line : sink->lines) {
        if (line.find("skill 'broken' not loaded") != std::string::npos) logged = true;
    }
    CHECK(logged);
}

TEST_CASE("a project skills path that is not a directory is logged, not skipped in silence",
          "[skill_registry][regression]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("proj/.minimal/skills", "a file\n");
    const auto registry = SkillRegistry::Load(config.dir);

    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    const auto all = registry.AllFor(config.dir / "proj");
    spdlog::set_default_logger(previous);

    CHECK(all.empty());
    bool logged = false;
    for (const auto& line : sink->lines) {
        if (line.find("is not a directory") != std::string::npos) logged = true;
    }
    CHECK(logged);
}

TEST_CASE("a project skills path that links to nothing or loops says so",
          "[skill_registry][regression]") {
    // A stat that fails past "absent" (a link loop) was skipped in silence,
    // and a link to nothing was called "not a directory".
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    std::filesystem::create_directories(config.dir / "proj" / ".minimal");
    std::filesystem::create_directories(config.dir / "proj" / ".claude");
    std::filesystem::create_directory_symlink(config.dir / "proj" / "gone",
                                              config.dir / "proj" / ".minimal" / "skills");
    const auto loop = config.dir / "proj" / ".claude" / "skills";
    std::filesystem::create_directory_symlink(loop, loop);
    const auto registry = SkillRegistry::Load(config.dir);

    auto sink = std::make_shared<LineSink>();
    const auto previous = spdlog::default_logger();
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink));
    const auto all = registry.AllFor(config.dir / "proj");
    spdlog::set_default_logger(previous);

    CHECK(all.empty());
    bool dangling = false;
    bool looped = false;
    for (const auto& line : sink->lines) {
        if (line.find(".minimal/skills is a link to nothing") != std::string::npos) dangling = true;
        if (line.find("cannot stat project skills path") != std::string::npos &&
            line.find(".claude/skills") != std::string::npos) {
            looped = true;
        }
    }
    CHECK(dangling);
    CHECK(looped);
}

TEST_CASE("a project skills directory or skill that links outside the repository is refused",
          "[skill_registry]") {
    TempConfigDir config;
    config.Write("proj/.git/HEAD", "ref: refs/heads/main\n");
    config.Write("outside/escaped/SKILL.md", "---\ndescription: e.\n---\nE.\n");
    config.Write("outside/whole/one/SKILL.md", "---\ndescription: o.\n---\nO.\n");
    config.Write("proj/.agents/skills/kept/SKILL.md", "---\ndescription: k.\n---\nK.\n");
    std::filesystem::create_directories(config.dir / "proj" / ".minimal" / "skills");
    std::filesystem::create_directories(config.dir / "proj" / ".claude");
    // A skills directory that IS a link out, and one skill entry that is.
    std::filesystem::create_directory_symlink(config.dir / "outside" / "whole",
                                              config.dir / "proj" / ".claude" / "skills");
    std::filesystem::create_directory_symlink(
        config.dir / "outside" / "escaped",
        config.dir / "proj" / ".minimal" / "skills" / "escaped");
    // A link that stays inside the repository is fine.
    std::filesystem::create_directory_symlink(
        config.dir / "proj" / ".agents" / "skills" / "kept",
        config.dir / "proj" / ".minimal" / "skills" / "aliased");

    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto project_root = std::filesystem::weakly_canonical(config.dir / "proj");

    const auto roots = registry.ReadRootsFor(project_root);
    for (const auto& root : roots) {
        INFO(root);
        CHECK(root != project_root / ".claude" / "skills");
    }
    CHECK(roots.size() == 3);  // global, .minimal/skills, .agents/skills

    CHECK(!registry.FindFor(project_root, "one").has_value());
    const auto escaped = registry.FindFor(project_root, "escaped");
    REQUIRE(escaped.has_value());
    CHECK(!escaped->loaded);
    CHECK(!registry.LoadBodyFor(project_root, "escaped").has_value());
    const auto aliased = registry.FindFor(project_root, "aliased");
    REQUIRE(aliased.has_value());
    CHECK(aliased->loaded);
    CHECK(registry.FindFor(project_root, "kept").has_value());

    CHECK(CountProjectSkills(project_root) == 2);  // aliased, kept
}

TEST_CASE("the project overlays cached stay bounded", "[skill_registry]") {
    TempConfigDir config;
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    for (std::size_t i = 0; i <= skills::kMaxCachedOverlays; ++i) {
        const auto root = config.dir / ("p" + std::to_string(i));
        std::filesystem::create_directories(root);
        (void)registry.AllFor(root);
    }
    CHECK(registry.CachedOverlays() <= skills::kMaxCachedOverlays);
}

TEST_CASE("a description past the cap is cut, not inlined whole", "[skill_registry]") {
    TempConfigDir config;
    config.Write("skills/long/SKILL.md", "---\ndescription: " +
                                             std::string(skills::kMaxSkillDescriptionBytes * 2, 'd') +
                                             "\n---\nBody.\n");
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    const auto meta = registry.Find("long");
    REQUIRE(meta.has_value());
    CHECK(meta->loaded);
    CHECK(meta->description.size() <= skills::kMaxSkillDescriptionBytes + std::string("…").size());
}

TEST_CASE("SkillProblems names each skill an edit left unloaded, with its reason",
          "[skill_registry][hot_reload]") {
    // What /reload shows of skills: the index is fresh on every lookup, but a
    // broken edit only drops the skill from the listing, silently.
    TempConfigDir config;
    config.Write("skills/release/SKILL.md", "---\nname: release\ndescription: Ship it.\n---\nbody\n");
    const SkillRegistry registry = SkillRegistry::Load(config.dir);
    CHECK(SkillProblems(registry, {}).empty());

    std::filesystem::remove(config.dir / "skills" / "release" / "SKILL.md");
    const auto problems = SkillProblems(registry, {});
    REQUIRE(problems.size() == 1);
    CHECK(problems[0] == "skill 'release' not loaded: no SKILL.md in directory");
}
