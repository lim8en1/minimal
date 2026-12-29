#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/startup_trust.hpp"
#include "minimal/commands/project_command_source.hpp"
#include "minimal/config/project_trust.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/plugins/project_trust_endpoint.hpp"

namespace fs = std::filesystem;
using minimal::config::ProjectLocalMode;
using minimal::config::ProjectTrust;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("project_trust_" + std::to_string(::getpid()) + "_" + std::to_string(counter()++));
        fs::create_directories(path);
        path = fs::canonical(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    static int& counter() { static int n = 0; return n; }
};

// A git-looking project: <root>/.git plus a nested working directory.
fs::path MakeRepo(const fs::path& base, const std::string& name) {
    const fs::path root = base / name;
    fs::create_directories(root / ".git");
    fs::create_directories(root / "src" / "deep");
    return root;
}

}  // namespace

TEST_CASE("trust covers the whole repository, not just the directory named", "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    ProjectTrust trust(tmp.path / "state" / "trusted.json", ProjectLocalMode::kTrusted);

    CHECK_FALSE(trust.Allows(repo));
    std::string error;
    REQUIRE(trust.Trust(repo / "src" / "deep", error));  // granted from a subdirectory
    CHECK(trust.Allows(repo));
    CHECK(trust.Allows(repo / "src"));
    CHECK_FALSE(trust.Allows(MakeRepo(tmp.path, "other")));
    CHECK(ProjectTrust::RootFor(repo / "src") == repo);
}

TEST_CASE("a directory without a git root is its own trust root", "[project_trust]") {
    TempDir tmp;
    const fs::path loose = tmp.path / "loose" / "sub";
    fs::create_directories(loose);
    ProjectTrust trust(tmp.path / "trusted.json", ProjectLocalMode::kTrusted);
    std::string error;
    REQUIRE(trust.Trust(loose, error));
    CHECK(trust.Allows(loose));
    CHECK_FALSE(trust.Allows(loose.parent_path()));
}

TEST_CASE("modes: all allows everything, none allows nothing, an empty root nothing",
          "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    CHECK(ProjectTrust(tmp.path / "a.json", ProjectLocalMode::kAll).Allows(repo));
    ProjectTrust none(tmp.path / "b.json", ProjectLocalMode::kNone);
    std::string error;
    REQUIRE(none.Trust(repo, error));
    CHECK_FALSE(none.Allows(repo));  // an explicit grant does not override "none"
    CHECK_FALSE(ProjectTrust(tmp.path / "c.json", ProjectLocalMode::kAll).Allows({}));
}

TEST_CASE("grants persist across instances and revoke removes them", "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path state = tmp.path / "trusted.json";
    {
        ProjectTrust trust(state, ProjectLocalMode::kTrusted);
        std::string error;
        REQUIRE(trust.Trust(repo, error));
    }
    ProjectTrust reloaded(state, ProjectLocalMode::kTrusted);
    CHECK(reloaded.Allows(repo));
    std::string error;
    REQUIRE(reloaded.Decline(repo, error));
    CHECK_FALSE(reloaded.Allows(repo));
    CHECK_FALSE(ProjectTrust(state, ProjectLocalMode::kTrusted).Allows(repo));
}

TEST_CASE("two instances sharing a state file keep each other's grants", "[project_trust]") {
    // Two servers over one config dir: each grant starts from the file, not
    // from what that instance loaded, so neither overwrites the other.
    TempDir tmp;
    const fs::path a = MakeRepo(tmp.path, "a");
    const fs::path b = MakeRepo(tmp.path, "b");
    const fs::path state = tmp.path / "t.json";
    ProjectTrust first(state, ProjectLocalMode::kTrusted);
    ProjectTrust second(state, ProjectLocalMode::kTrusted);
    std::string error;
    REQUIRE(first.Trust(a, error));
    REQUIRE(second.Trust(b, error));
    CHECK(second.Allows(a));  // picked up while recording its own grant
    const ProjectTrust reloaded(state, ProjectLocalMode::kTrusted);
    CHECK(reloaded.Allows(a));
    CHECK(reloaded.Allows(b));

    REQUIRE(first.Decline(b, error));  // a revoke likewise starts from the file
    CHECK(ProjectTrust(state, ProjectLocalMode::kTrusted).Allows(a));
    CHECK_FALSE(ProjectTrust(state, ProjectLocalMode::kTrusted).Allows(b));
    // Regression: the other server, which recorded nothing since, kept
    // allowing the root it was told no for -- its answers were read once.
    CHECK_FALSE(second.Allows(b));
    CHECK(second.Decision(b) == minimal::config::TrustDecision::kDeclined);
}

TEST_CASE("a no is recorded too, and each answer replaces the other", "[project_trust]") {
    // The TUI asks once per project: a recorded no is what keeps it from
    // asking again, and it gates nothing more than no answer at all.
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path state = tmp.path / "trusted.json";
    using minimal::config::TrustDecision;
    ProjectTrust trust(state, ProjectLocalMode::kTrusted);
    CHECK(trust.Decision(repo / "src") == TrustDecision::kUndecided);
    CHECK(trust.Decision("") == TrustDecision::kUndecided);

    std::string error;
    REQUIRE(trust.Decline(repo / "src" / "deep", error));  // the git root is what is recorded
    CHECK(trust.Decision(repo) == TrustDecision::kDeclined);
    CHECK_FALSE(trust.Allows(repo));
    CHECK(ProjectTrust(state, ProjectLocalMode::kTrusted).Decision(repo) ==
          TrustDecision::kDeclined);

    REQUIRE(trust.Trust(repo, error));
    CHECK(trust.Decision(repo) == TrustDecision::kTrusted);
    CHECK(ProjectTrust(state, ProjectLocalMode::kTrusted).Decision(repo) ==
          TrustDecision::kTrusted);
    REQUIRE(trust.Decline(repo, error));
    const ProjectTrust reloaded(state, ProjectLocalMode::kTrusted);
    CHECK(reloaded.Decision(repo) == TrustDecision::kDeclined);
    CHECK(reloaded.trusted().empty());

    // A file with grants only (no "declined" list) reads as no "no"s.
    const fs::path grants_only = tmp.path / "grants.json";
    std::ofstream(grants_only) << R"({"version": 1, "trusted": [")" << repo.string() << R"("]})";
    CHECK(ProjectTrust(grants_only, ProjectLocalMode::kTrusted).Decision(repo) ==
          TrustDecision::kTrusted);
}

TEST_CASE("a corrupt state file trusts nothing", "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path state = tmp.path / "trusted.json";
    {
        std::ofstream out(state);
        out << "{ not json";
    }
    ProjectTrust trust(state, ProjectLocalMode::kTrusted);
    CHECK_FALSE(trust.Allows(repo));
    std::string error;
    REQUIRE(trust.Trust(repo, error));  // and is recoverable by trusting again
    CHECK(ProjectTrust(state, ProjectLocalMode::kTrusted).Allows(repo));
}

TEST_CASE("a trusted entry that is not a list trusts nothing", "[project_trust]") {
    // A range-for over a bare string yields the string: {"trusted": "/repo"}
    // granted trust instead of failing closed.
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path state = tmp.path / "trusted.json";
    {
        ProjectTrust trust(state, ProjectLocalMode::kTrusted);
        std::string error;
        REQUIRE(trust.Trust(repo, error));
    }
    nlohmann::json doc;
    {
        std::ifstream in(state);
        doc = nlohmann::json::parse(in);
    }
    REQUIRE(doc.at("trusted").size() == 1);
    doc["trusted"] = doc.at("trusted").at(0);
    {
        std::ofstream out(state);
        out << doc.dump();
    }
    CHECK_FALSE(ProjectTrust(state, ProjectLocalMode::kTrusted).Allows(repo));
}

TEST_CASE("a failed write leaves the in-memory set unchanged", "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    // The state "file" is a directory: the write cannot succeed.
    const fs::path state = tmp.path / "trusted.json";
    fs::create_directories(state);
    ProjectTrust trust(state, ProjectLocalMode::kTrusted);
    std::string error;
    CHECK_FALSE(trust.Trust(repo, error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(trust.Allows(repo));
}

TEST_CASE("a grant waits out another server's write, and leaves no lock file behind",
          "[project_trust]") {
    // Regression: the write borrowed the database's non-blocking lock, so a
    // second server answering at the same moment failed with a 'database in
    // use' error, and a trusted_projects.json.lock stayed in the config dir.
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path config = tmp.path / "config";
    fs::create_directories(config);
    const fs::path state = config / "trusted_projects.json";

    // Another server mid-write: it holds the config dir's lock for a moment.
    const int held = ::open(config.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(held >= 0);
    REQUIRE(::flock(held, LOCK_EX | LOCK_NB) == 0);
    std::thread release([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        ::close(held);
    });

    ProjectTrust trust(state, ProjectLocalMode::kTrusted);
    std::string error;
    CHECK(trust.Trust(repo, error));
    CHECK(error.empty());
    release.join();
    CHECK(trust.Allows(repo));
    for (const auto& entry : fs::directory_iterator(config)) {
        CHECK(entry.path().filename() == "trusted_projects.json");
    }
}

TEST_CASE("concurrent grants all land", "[project_trust]") {
    TempDir tmp;
    ProjectTrust trust(tmp.path / "t.json", ProjectLocalMode::kTrusted);
    std::vector<fs::path> repos;
    for (int i = 0; i < 8; ++i) repos.push_back(MakeRepo(tmp.path, "r" + std::to_string(i)));
    std::vector<std::thread> threads;
    for (const auto& repo : repos) {
        threads.emplace_back([&trust, repo] {
            std::string error;
            trust.Trust(repo, error);
        });
    }
    for (auto& thread : threads) thread.join();
    for (const auto& repo : repos) CHECK(trust.Allows(repo));
    CHECK(trust.trusted().size() == 8);
}

TEST_CASE("project_local.mode parses and rejects unknown values", "[project_trust][settings]") {
    using minimal::config::ParseSettingsConfig;
    CHECK(ParseSettingsConfig(nlohmann::json::object()).project_local.mode ==
          ProjectLocalMode::kTrusted);
    CHECK(ParseSettingsConfig({{"project_local", {{"mode", "all"}}}}).project_local.mode ==
          ProjectLocalMode::kAll);
    CHECK(ParseSettingsConfig({{"project_local", {{"mode", "none"}}}}).project_local.mode ==
          ProjectLocalMode::kNone);
    CHECK_THROWS(ParseSettingsConfig({{"project_local", {{"mode", "sometimes"}}}}));
    CHECK_THROWS(ParseSettingsConfig({{"project_local", "all"}}));
}

namespace {
struct CountingProvider : minimal::commands::ProjectCommandProvider {
    mutable int registered = 0;
    void RegisterProjectCommands(minimal::commands::CommandRegistry&,
                                 const std::filesystem::path&) const override {
        ++registered;
    }
    std::string ProjectCommandsFingerprint(const std::filesystem::path&) const override {
        return "fp";
    }
};
}  // namespace

TEST_CASE("ProjectCommandSource asks plugins only for trusted roots", "[project_trust][commands]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    ProjectTrust trust(tmp.path / "t.json", ProjectLocalMode::kTrusted);
    CountingProvider provider;
    minimal::commands::ProjectCommandSource source(provider, &trust);

    auto untrusted = source.For(repo);
    REQUIRE(untrusted != nullptr);
    CHECK(provider.registered == 0);  // the plugin never saw the directory

    std::string error;
    REQUIRE(trust.Trust(repo, error));
    CHECK(source.For(repo) != nullptr);
    CHECK(provider.registered == 1);

    REQUIRE(trust.Decline(repo, error));
    const int before = provider.registered;
    CHECK(source.For(repo) == untrusted);  // the shared empty registry again
    CHECK(provider.registered == before);

    // No trust object: no gate (the pre-existing behaviour tests rely on).
    CountingProvider open_provider;
    minimal::commands::ProjectCommandSource open_source(open_provider);
    open_source.For(repo);
    CHECK(open_provider.registered == 1);
}

TEST_CASE("InspectProjectLocal counts what a project would contribute", "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    CHECK(minimal::config::InspectProjectLocal(repo).empty());
    CHECK(minimal::config::InspectProjectLocal(repo).Describe() == "nothing");

    auto touch = [](const fs::path& path) {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "x";
    };
    touch(repo / ".minimal" / "agents" / "a.md");
    touch(repo / ".minimal" / "agents" / "b.md");
    touch(repo / ".minimal" / "agents" / ".hidden.md");  // listed as a preset, so counted
    touch(repo / ".minimal" / "agents" / "notes.txt");   // not an agent
    touch(repo / ".minimal" / "skills" / "one" / "SKILL.md");
    touch(repo / ".claude" / "skills" / "two" / "SKILL.md");
    touch(repo / ".minimal" / "commands" / "c.md");

    // Core counts its own agents; skills/ and commands/ belong to whichever
    // plugin loads them, so without a provider they are not core's to count.
    const auto core_only = minimal::config::InspectProjectLocal(repo / "src");  // from a subdir
    CHECK(core_only.CountOf("agent") == 3);
    CHECK(core_only.CountOf("skill") == 0);
    CHECK(core_only.CountOf("command") == 0);
    CHECK(core_only.Describe() == "3 agents");

    struct Commands : minimal::config::ProjectContentProvider {
        void DescribeProjectContent(const fs::path&,
                                    std::vector<minimal::config::ProjectContentCount>& out) const override {
            out.push_back({"command", "commands", 1});
            out.push_back({"command", "commands", 2});  // a second source merges
            out.push_back({"widget", "widgets", 0});    // zero counts stay out
        }
    } commands;
    const auto inventory = minimal::config::InspectProjectLocal(repo / "src", &commands);
    CHECK(inventory.CountOf("command") == 3);
    CHECK(inventory.Describe() == "3 agents, 3 commands");
}

// --- the `trust` endpoint and the TUI's startup question -------------------------

TEST_CASE("trust endpoint: status names the root and the answer; decide records it",
          "[project_trust]") {
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    ProjectTrust trust(tmp.path / "t.json", ProjectLocalMode::kTrusted);
    minimal::plugins::ProjectTrustEndpoint endpoint(trust);
    using nlohmann::json;
    const std::string inside = json{{"project_root", (repo / "src").string()}}.dump();

    auto status = json::parse(endpoint.Call("status", inside));
    CHECK(status["mode"] == "trusted");
    CHECK(status["root"] == repo.string());
    CHECK(status["decision"] == "undecided");
    CHECK(status["found"] == "nothing");

    auto decided = json::parse(endpoint.Call(
        "decide", json{{"project_root", (repo / "src").string()}, {"trust", false}}.dump()));
    CHECK(decided["decision"] == "declined");
    CHECK(json::parse(endpoint.Call("status", inside))["decision"] == "declined");
    decided = json::parse(endpoint.Call(
        "decide", json{{"project_root", repo.string()}, {"trust", true}}.dump()));
    CHECK(decided["decision"] == "trusted");
    CHECK(trust.Allows(repo / "src" / "deep"));

    // Refusals.
    CHECK(json::parse(endpoint.Call("decide", inside)).contains("error"));  // no "trust"
    CHECK(json::parse(endpoint.Call(
              "decide", R"({"project_root": "relative/dir", "trust": true})"))
              .contains("error"));
    CHECK(json::parse(endpoint.Call("status", R"({"project_root": "relative/dir"})"))["root"] ==
          "");
    // A directory nothing created yet is not answered for.
    CHECK(json::parse(endpoint.Call("decide", json{{"project_root", (tmp.path / "later").string()},
                                                   {"trust", true}}
                                                  .dump()))
              .contains("error"));
    CHECK_FALSE(trust.Allows(tmp.path / "later"));
    CHECK(json::parse(endpoint.Call("nope", "{}"))["error"] == "unknown method: nope");
    CHECK(json::parse(endpoint.Call("status", "[]")).contains("error"));

    ProjectTrust all(tmp.path / "all.json", ProjectLocalMode::kAll);
    minimal::plugins::ProjectTrustEndpoint all_endpoint(all);
    CHECK(json::parse(all_endpoint.Call("status", inside))["mode"] == "all");
    CHECK(json::parse(all_endpoint.Call(
              "decide", json{{"project_root", repo.string()}, {"trust", true}}.dump()))
              .contains("error"));
}

TEST_CASE("trust endpoint: status counts what the asking directory would load",
          "[project_trust][regression]") {
    // It inspected the root alone, so a session in <repo>/src whose only
    // project content is under <repo>/src was told "nothing" by the trust
    // prompt, while a grant enables it.
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    fs::create_directories(repo / "src" / ".minimal" / "agents");
    std::ofstream(repo / "src" / ".minimal" / "agents" / "near.md") << "---\nname: near\n---\n";
    ProjectTrust trust(tmp.path / "t.json", ProjectLocalMode::kTrusted);
    minimal::plugins::ProjectTrustEndpoint endpoint(trust);
    const auto status = nlohmann::json::parse(endpoint.Call(
        "status", nlohmann::json{{"project_root", (repo / "src").string()}}.dump()));
    CHECK(status["root"] == repo.string());
    CHECK(status["found"] == "1 agent");
}

TEST_CASE("startup trust question: asked only for an undecided project under mode trusted",
          "[project_trust]") {
    using minimal::client::TrustQuestionFrom;
    const auto question = TrustQuestionFrom(
        R"({"mode": "trusted", "root": "/r", "decision": "undecided", "found": "1 skill"})");
    REQUIRE(question.has_value());
    CHECK(question->root == "/r");
    CHECK(question->title == "Trust /r?");
    CHECK(question->detail.find("found now: 1 skill") != std::string::npos);
    // Core names neither the plugins' content kinds nor their commands.
    for (const char* plugin_word :
         {"agents", "skills", "commands", "memory", "/trust-directory", "/untrust"}) {
        CAPTURE(plugin_word);
        CHECK(question->detail.find(plugin_word) == std::string::npos);
    }

    CHECK_FALSE(TrustQuestionFrom(R"({"mode": "trusted", "root": "/r", "decision": "declined"})"));
    CHECK_FALSE(TrustQuestionFrom(R"({"mode": "trusted", "root": "/r", "decision": "trusted"})"));
    CHECK_FALSE(TrustQuestionFrom(R"({"mode": "all", "root": "/r", "decision": "undecided"})"));
    CHECK_FALSE(TrustQuestionFrom(R"({"mode": "trusted", "root": "", "decision": "undecided"})"));
    CHECK_FALSE(TrustQuestionFrom("not json"));
    // Wrong-typed fields are an unparseable answer too, not a json::type_error
    // thrown out of the TUI's startup.
    CHECK_NOTHROW(TrustQuestionFrom(R"({"mode": 1, "root": "/r", "decision": "undecided"})"));
    CHECK_FALSE(TrustQuestionFrom(R"({"mode": 1, "root": "/r", "decision": "undecided"})"));
    CHECK_FALSE(TrustQuestionFrom(R"({"mode": "trusted", "root": 42, "decision": "undecided"})"));
    const auto odd_found = TrustQuestionFrom(
        R"({"mode": "trusted", "root": "/r", "decision": "undecided", "found": 3})");
    REQUIRE(odd_found);
    CHECK(odd_found->detail.find("found now: nothing") != std::string::npos);
    CHECK(minimal::client::TrustOptions() == std::vector<std::string>{"yes", "no", "quit"});
}

TEST_CASE("a retargeted symlink is judged by where it points now", "[project_trust]") {
    // Regression: the remembered root was keyed by the path as given, so a
    // symlink retargeted from a trusted repository to an untrusted one kept
    // being allowed while content was read from the new target.
    TempDir tmp;
    const fs::path trusted = MakeRepo(tmp.path, "trusted");
    const fs::path other = MakeRepo(tmp.path, "other");
    const fs::path link = tmp.path / "link";
    fs::create_directory_symlink(trusted, link);
    ProjectTrust trust(tmp.path / "state" / "trusted.json", ProjectLocalMode::kTrusted);
    std::string error;
    REQUIRE(trust.Trust(trusted, error));
    CHECK(trust.Allows(link));

    fs::remove(link);
    fs::create_directory_symlink(other, link);
    CHECK_FALSE(trust.Allows(link));
}

TEST_CASE("an unreadable state file is not overwritten by a new answer", "[project_trust]") {
    // Regression: a read failure read as "nothing recorded", and the next
    // answer rewrote the file with that one answer alone.
    if (::geteuid() == 0) {
        WARN("skipped: running as root, which bypasses POSIX read permissions");
        return;
    }
    TempDir tmp;
    const fs::path repo = MakeRepo(tmp.path, "repo");
    const fs::path state = tmp.path / "trusted.json";
    const std::string before = R"({"version": 1, "trusted": ["/elsewhere"], "declined": []})";
    { std::ofstream(state) << before; }
    fs::permissions(state, fs::perms::none);
    ProjectTrust trust(state, ProjectLocalMode::kTrusted);
    std::string error;
    CHECK_FALSE(trust.Trust(repo, error));
    CHECK(error.find("could not read") != std::string::npos);
    fs::permissions(state, fs::perms::owner_read | fs::perms::owner_write);
    std::ifstream in(state);
    const std::string after((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(after == before);
}
