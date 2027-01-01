// Read roots: the directories outside a project that a plugin's own content
// lives in (ToolRegistry::AddReadRoots). A rule that only reads is not held
// to the outside-the-project default there; its patterns still decide, and
// writes never change. The bundled contributors -- skills and memory -- name
// only where they load from, a project's directories only when it is trusted.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "fakes.hpp"
#include "memory_files.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/plugin_config.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "skill_registry.hpp"

using namespace minimal;
using minimal::tools::PermissionMode;
namespace fs = std::filesystem;

namespace {

fs::path Canonical(const fs::path& path) { return fs::weakly_canonical(path); }

// `path` is `root` or under it.
bool Within(const fs::path& path, const fs::path& root) {
    const auto relative = path.lexically_relative(root);
    return !relative.empty() && *relative.begin() != "..";
}

// Sets an environment variable for one scope, restoring it after: the
// tests share one process when run together.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) old_ = old;
        if (value != nullptr) {
            ::setenv(name, value, 1);
        } else {
            ::unsetenv(name);
        }
    }
    ~ScopedEnv() {
        if (old_) {
            ::setenv(name_, old_->c_str(), 1);
        } else {
            ::unsetenv(name_);
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    const char* name_;
    std::optional<std::string> old_;
};

class FakeTrust final : public config::ProjectTrustQuery {
public:
    bool trusted = false;
    bool Allows(const fs::path&) const override { return trusted; }
};

// A read and a write tool, judged by rules shaped like the bundled ones:
// allowed in the project; outside it the outside rule's mode.
struct Gate {
    testing::TempDir project;
    testing::TempDir elsewhere;  // a read root, unless a test says otherwise
    tools::ToolRegistry registry;
    tools::PermissionPolicy policy;

    explicit Gate(PermissionMode outside = PermissionMode::Ask) {
        for (const char* name : {"read", "write"}) {
            auto tool = std::make_unique<testing::FakeTool>(name);
            tool->set_path_key("path");
            registry.Register(std::move(tool));
        }
        policy = testing::Rules({{"read", PermissionMode::AlwaysAllow},
                                 {"write", PermissionMode::AlwaysAllow}},
                                outside);
        policy.tools["read"].reads_only = true;
    }

    void Root(const std::string& plugin, fs::path root) {
        registry.SetAttribution(plugin);
        registry.AddReadRoots([root](const fs::path&) { return std::vector<fs::path>{root}; });
        registry.ClearAttribution();
    }

    PermissionMode Verdict(const std::string& tool, const fs::path& path) {
        testing::UnreachablePermissionChecker checker;
        tools::ToolExecutor executor(registry, checker, policy, {},
                                     tools::PermissionRunMode::Normal);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = project.path();
        nlohmann::json input{{"path", path.string()}};
        if (tool == "write") input["content"] = "x";
        const auto verdict = executor.Explain(tool, input, ctx);
        REQUIRE(verdict.has_value());
        INFO(tool << " " << path << ": " << verdict->reason);
        return verdict->mode;
    }
};

// The skills and memory roots of `config_dir` for `project_root`, as the
// plugins register them (trusted: no gate).
std::vector<fs::path> BundledRoots(const fs::path& config_dir, const fs::path& project_root) {
    std::vector<fs::path> roots =
        skills::SkillRegistry::Load(config_dir).ReadRootsFor(project_root);
    memory::Locations where;
    where.config_dir = config_dir;
    where.project_root = project_root;
    where.project_trusted = true;
    for (auto& root : memory::ReadRoots(where)) roots.push_back(std::move(root));
    return roots;
}

}  // namespace

TEST_CASE("read roots are canonical and counted once; a relative one is dropped",
          "[read_roots]") {
    testing::TempDir dir;
    fs::create_directories(dir.path() / "skills");
    tools::ToolRegistry registry;
    registry.SetAttribution("one");
    registry.AddReadRoots([&](const fs::path&) {
        return std::vector<fs::path>{dir.path() / "skills", dir.path() / "x" / ".." / "skills",
                                     dir.path() / "skills" / "", fs::path("relative/skills")};
    });
    registry.SetAttribution("two");  // the same directory from another plugin
    registry.AddReadRoots(
        [&](const fs::path&) { return std::vector<fs::path>{dir.path() / "skills"}; });
    registry.SetAttribution("broken");
    registry.AddReadRoots(
        [](const fs::path&) -> std::vector<fs::path> { throw std::runtime_error("boom"); });
    registry.ClearAttribution();

    const auto roots = registry.ReadRootsFor(dir.path());
    REQUIRE(roots.size() == 1);
    CHECK(roots.front() == Canonical(dir.path() / "skills"));
    CHECK(tools::InReadRoot(Canonical(dir.path() / "skills" / "a" / "SKILL.md"), roots));
    CHECK_FALSE(tools::InReadRoot(Canonical(dir.path() / "skills-other" / "x"), roots));
    CHECK_FALSE(tools::InReadRoot(Canonical(dir.path()), roots));
    // A trailing separator names the same directory, on either side.
    CHECK(tools::InReadRoot(roots.front() / "", roots));
    CHECK(tools::InReadRoot(Canonical(dir.path() / "skills") / "a",
                            std::vector<fs::path>{roots.front() / ""}));
}

TEST_CASE("a plugin's read roots leave with it", "[read_roots]") {
    testing::TempDir dir;
    tools::ToolRegistry registry;
    registry.SetAttribution("gone");
    registry.AddReadRoots([&](const fs::path&) { return std::vector<fs::path>{dir.path()}; });
    registry.ClearAttribution();
    REQUIRE(registry.ReadRootsFor(dir.path()).size() == 1);
    registry.RemoveByAttribution("gone");
    CHECK(registry.ReadRootsFor(dir.path()).empty());
}

TEST_CASE("in a read root a read is not outside; a write still is",
          "[read_roots][tool_executor]") {
    Gate gate;
    const fs::path file = gate.elsewhere.path() / "skill" / "notes.md";

    // No plugin names the directory: outside the project, so it asks.
    CHECK(gate.Verdict("read", file) == PermissionMode::Ask);

    gate.Root("skills", gate.elsewhere.path());
    CHECK(gate.Verdict("read", file) == PermissionMode::AlwaysAllow);
    CHECK(gate.Verdict("read", gate.elsewhere.path()) == PermissionMode::AlwaysAllow);
    CHECK(gate.Verdict("write", file) == PermissionMode::Ask);
    // Beside the root is outside as ever.
    CHECK(gate.Verdict("read", gate.elsewhere.path().parent_path() / "other") ==
          PermissionMode::Ask);
    // A rule that does not declare itself reads-only is not lifted.
    gate.policy.tools["read"].reads_only = false;
    CHECK(gate.Verdict("read", file) == PermissionMode::Ask);
}

TEST_CASE("a read root opens reads where everything outside is denied",
          "[read_roots][tool_executor]") {
    Gate gate(PermissionMode::AlwaysDeny);
    gate.Root("memory", gate.elsewhere.path());
    CHECK(gate.Verdict("read", gate.elsewhere.path() / "fact.md") == PermissionMode::AlwaysAllow);
    CHECK(gate.Verdict("write", gate.elsewhere.path() / "fact.md") == PermissionMode::AlwaysDeny);
    CHECK(gate.Verdict("read", "/etc/hosts") == PermissionMode::AlwaysDeny);
}

TEST_CASE("an operator's deny or ask beats a read root", "[read_roots][tool_executor]") {
    Gate gate;
    gate.Root("skills", gate.elsewhere.path());
    const fs::path root = Canonical(gate.elsewhere.path());
    auto& read = gate.policy.tools["read"];
    // On the outside rule ...
    read.outside->patterns.push_back({(root / "private" / "**").string(),
                                      PermissionMode::AlwaysDeny});
    read.outside->patterns.push_back({(root / "ask" / "**").string(), PermissionMode::Ask});
    // ... and on the call rule, which matches the absolute path anywhere.
    read.call.patterns.push_back({"**/*.key", PermissionMode::AlwaysDeny});

    CHECK(gate.Verdict("read", gate.elsewhere.path() / "private" / "x.md") ==
          PermissionMode::AlwaysDeny);
    CHECK(gate.Verdict("read", gate.elsewhere.path() / "ask" / "x.md") == PermissionMode::Ask);
    CHECK(gate.Verdict("read", gate.elsewhere.path() / "a" / "id.key") ==
          PermissionMode::AlwaysDeny);
    CHECK(gate.Verdict("read", gate.elsewhere.path() / "a" / "x.md") ==
          PermissionMode::AlwaysAllow);
}

TEST_CASE("skills: a project's skill directories are read roots only once it is trusted",
          "[read_roots][skill_registry]") {
    testing::TempDir dir;
    const fs::path project = dir.path() / "proj";
    fs::create_directories(project / ".git");
    skills::SkillRegistry registry = skills::SkillRegistry::Load(dir.path() / "config");
    FakeTrust trust;
    registry.SetProjectTrust(&trust);

    auto roots = registry.ReadRootsFor(project);
    CHECK(roots == std::vector<fs::path>{dir.path() / "config" / "skills"});

    trust.trusted = true;
    roots = registry.ReadRootsFor(project);
    for (auto& root : roots) root = Canonical(root);
    for (const char* overlay : {".minimal/skills", ".claude/skills", ".agents/skills"}) {
        INFO(overlay);
        CHECK(std::find(roots.begin(), roots.end(), Canonical(project) / overlay) != roots.end());
    }
}

TEST_CASE("memory: a project's entry directories are read roots only once it is trusted",
          "[read_roots][memory]") {
    memory::Locations where;
    where.config_dir = "/cfg/minimal";
    where.project_root = "/work/proj";
    where.project_trusted = false;
    CHECK(memory::ReadRoots(where) ==
          std::vector<fs::path>{"/cfg/minimal/memory", "/cfg/minimal/skills"});
    where.project_trusted = true;
    CHECK(memory::ReadRoots(where) ==
          std::vector<fs::path>{"/cfg/minimal/memory", "/cfg/minimal/skills",
                                "/work/proj/.minimal/memory", "/work/proj/.minimal/skills"});
}

TEST_CASE("the bundled read roots never take in /, the home directory or above it",
          "[read_roots][bundled]") {
    // A home of its own, and the config dir where it defaults to under it.
    testing::TempDir dir;
    const fs::path home = Canonical(dir.path()) / "home";
    const fs::path project = home / "work" / "proj";
    fs::create_directories(project / ".git");
    const ScopedEnv home_env("HOME", home.c_str());
    const ScopedEnv xdg_env("XDG_CONFIG_HOME", nullptr);
    const ScopedEnv config_env("MINIMAL_CONFIG_DIR", nullptr);
    REQUIRE(Within(common::ConfigDir(), home));

    const auto roots = BundledRoots(common::ConfigDir(), project);
    REQUIRE_FALSE(roots.empty());
    for (const auto& root : roots) {
        INFO(root);
        const fs::path canonical = Canonical(root);
        CHECK(canonical != canonical.root_path());
        CHECK_FALSE(Within(home, canonical));  // home itself, or an ancestor of it
    }
}

TEST_CASE("the built skills and memory plugins register their roots, and none when disabled",
          "[read_roots][plugins]") {
    testing::TempDir dir;
    const fs::path config = Canonical(dir.path()) / "config";
    fs::create_directories(config);
    const ScopedEnv config_env("MINIMAL_CONFIG_DIR", config.c_str());
    const fs::path project = dir.path() / "proj";
    fs::create_directories(project);

    // Copies of the built modules, loaded from here: a loaded plugin is never
    // unloaded, and each builds its state once per process from the config
    // dir of the first load. Another case in this process that loaded the
    // built file first (with its own config dir) would hand that state to
    // this one. A copy at a path of its own is an image of its own.
    const fs::path modules = dir.path() / "modules";
    for (const char* name : {"skills", "memory"}) {
        const std::string file = std::string(name) + ".so";
        fs::create_directories(modules / name);
        fs::copy_file(fs::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) / name / file,
                      modules / name / file);
    }

    const auto load = [&](bool enabled) {
        auto registry = std::make_unique<tools::ToolRegistry>();
        plugins::HostRegistries host;
        host.tools = registry.get();
        plugins::PluginLoader loader{host};
        std::vector<common::PluginFileCandidate> candidates;
        for (const char* name : {"skills", "memory"}) {
            common::PluginFileCandidate candidate;
            candidate.file = modules / name / (std::string(name) + ".so");
            candidate.provenance = common::PluginProvenance::Bundled;
            candidate.enabled = enabled;
            candidates.push_back(candidate);
        }
        for (const auto& record : loader.LoadAll(candidates)) {
            INFO(record.name << ": " << record.error);
            CHECK(record.error.empty());
        }
        return registry->ReadRootsFor(project);
    };

    // Disabled -- never loaded -- they leave nothing behind.
    CHECK(load(false).empty());

    const auto roots = load(true);
    // <config>/skills from both plugins, counted once.
    CHECK(std::count(roots.begin(), roots.end(), config / "skills") == 1);
    CHECK(std::count(roots.begin(), roots.end(), config / "memory") == 1);
}
