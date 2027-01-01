#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>

#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/render/syntax_highlighter.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/client/plugins/client_plugin_loader.hpp"
#include "minimal/client/plugin_method_call.hpp"
#include "minimal/client/tui_bootstrap.hpp"
#include "log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal::client;

namespace {

class NullMessageRenderer final : public plugins::MessageRenderer {
public:
    ftxui::Element Render(const minimal::client::ChatRow&, const minimal::client::Theme&,
                          const plugins::RowRenderContext&) const override {
        return ftxui::text("");
    }
};
// RAII env var override, same pattern as config_paths_test.cpp.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        ::setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

// fd 2 into `path` while alive -- restored on a throw too: what startup
// prints to the terminal.
class StderrToFile {
public:
    explicit StderrToFile(const std::filesystem::path& path) {
        std::fflush(stderr);
        saved_ = ::dup(STDERR_FILENO);
        const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (saved_ >= 0 && file >= 0) ::dup2(file, STDERR_FILENO);
        if (file >= 0) ::close(file);
    }
    ~StderrToFile() {
        std::fflush(stderr);
        if (saved_ < 0) return;
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
    }
    StderrToFile(const StderrToFile&) = delete;
    StderrToFile& operator=(const StderrToFile&) = delete;

private:
    int saved_ = -1;
};

std::string ReadText(const std::filesystem::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
}  // namespace

// Regression for a dangling-pointer crash (SIGSEGV on the first fenced code
// block, in every session thereafter): BuildTuiEnvironment used to assemble
// the grammar table as a BuildTuiEnvironment-local std::vector and hand
// SyntaxHighlighter a pointer into it, so the vector's storage was freed the
// moment BuildTuiEnvironment returned -- exactly the "closures/pointers
// outlive the object they point into" bug class the header's
// address-stability contract otherwise guards against. `languages` is now a
// TuiEnvironment field for this reason; this test builds a real environment,
// lets BuildTuiEnvironment return, and then exercises the exact crash path
// (Highlight on a cpp code block) against `env` well after that return. Under
// build-asan this reliably use-after-free's without the fix.
#ifndef MINIMAL_UI_KIT_PLUGIN
#error "MINIMAL_UI_KIT_PLUGIN must name the built ui-kit plugin"
#endif
#ifndef MINIMAL_CHAT_VIEW_PLUGIN
#error "MINIMAL_CHAT_VIEW_PLUGIN must name the built chat-view plugin"
#endif
#ifndef MINIMAL_TASKS_VIEW_PLUGIN
#error "MINIMAL_TASKS_VIEW_PLUGIN must name the built tasks-view plugin"
#endif
#ifndef MINIMAL_SESSION_VIEW_PLUGIN
#error "MINIMAL_SESSION_VIEW_PLUGIN must name the built session-view plugin"
#endif
#ifndef MINIMAL_COST_VIEW_PLUGIN
#error "MINIMAL_COST_VIEW_PLUGIN must name the built cost-view plugin"
#endif
#ifndef MINIMAL_CHECKLIST_VIEW_PLUGIN
#error "MINIMAL_CHECKLIST_VIEW_PLUGIN must name the built checklist-view plugin"
#endif
#ifndef MINIMAL_PROMPT_EDITOR_PLUGIN
#error "MINIMAL_PROMPT_EDITOR_PLUGIN must name the built prompt-editor plugin"
#endif
#ifndef MINIMAL_SESSION_EXPORT_PLUGIN
#error "MINIMAL_SESSION_EXPORT_PLUGIN must name the built session-export plugin"
#endif
#ifndef MINIMAL_CONSENT_PROMPTS_PLUGIN
#error "MINIMAL_CONSENT_PROMPTS_PLUGIN must name the built consent-prompts plugin"
#endif

namespace {

// The widget-kit slot and core's prompt kinds are required, and from the
// test binary the bundled plugin dir is not the build's (it probes relative
// to the executable): the built plugins go in as user plugins, enabled.
void SeedPlugins(const std::filesystem::path& config_dir,
                 const std::vector<std::filesystem::path>& plugins) {
    std::filesystem::create_directories(config_dir / "client-plugins");
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& plugin : plugins) {
        std::filesystem::copy_file(plugin, config_dir / "client-plugins" / plugin.filename());
        entries.push_back(
            {{"file", plugin.filename().string()}, {"provenance", "user"}, {"enabled", true}});
    }
    std::ofstream(config_dir / "client-plugins.json") << nlohmann::json{{"plugins", entries}}.dump();
}

void SeedRequiredPlugins(const std::filesystem::path& config_dir) {
    SeedPlugins(config_dir, {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN,
                             MINIMAL_PROMPT_EDITOR_PLUGIN, MINIMAL_CHAT_VIEW_PLUGIN});
}

}  // namespace

// The client side of the server's plugin_matrix: with no client plugin at
// all the TUI refuses to start -- nothing fills the required widget-kit slot
// -- with any one required plugin alone it refuses, with all of them it starts.
TEST_CASE("the TUI starts only with every required plugin: kit, prompts, editor, chat",
          "[tui_bootstrap][widget_kit][prompts]") {
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    {
        minimal::testing::TempDir config_dir;
        ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
        TuiEnvironment env;
        CHECK_FALSE(BuildTuiEnvironment(client, env));
    }
    for (const char* only : {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN,
                             MINIMAL_PROMPT_EDITOR_PLUGIN, MINIMAL_CHAT_VIEW_PLUGIN}) {
        INFO(only);
        minimal::testing::TempDir config_dir;
        SeedPlugins(config_dir.path(), {only});
        ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
        TuiEnvironment env;
        CHECK_FALSE(BuildTuiEnvironment(client, env));
    }
    {
        minimal::testing::TempDir config_dir;
        SeedRequiredPlugins(config_dir.path());
        ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
        TuiEnvironment env;
        REQUIRE(BuildTuiEnvironment(client, env));
        CHECK(env.registries.widget_kit.holder() == "ui-kit");
        CHECK(env.registries.prompt_renderers.Find("permission") != nullptr);
        CHECK(env.registries.prompt_editor.holder() == "prompt-editor");
        // Its actions are bindable: the defaults it declared are in the keymap.
        CHECK(env.keybindings.KeyFor("prompt.newline") == "alt+enter");
    }
}

TEST_CASE("a view's declared actions are bound, rebindable, and matched for it",
          "[tui_bootstrap][view_actions]") {
    // ViewSpec::actions: the tasks panel declares the list.* keys and its
    // filters' own; core registers their defaults where keybindings.json
    // binds nothing, and the view matches them through the context's keys.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedPlugins(config_dir.path(), {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN,
                                    MINIMAL_PROMPT_EDITOR_PLUGIN, MINIMAL_CHAT_VIEW_PLUGIN,
                                    MINIMAL_TASKS_VIEW_PLUGIN});
    std::ofstream(config_dir.path() / "keybindings.json") << R"({"list.down": "j"})";
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    TuiEnvironment env;
    REQUIRE(BuildTuiEnvironment(client, env));
    CHECK(env.keybindings.KeyFor("tasks.panel.running") == "ctrl+r");
    CHECK(env.keybindings.KeyFor("list.find") == "/");
    CHECK(env.keybindings.KeyFor("list.down") == "j");   // the user's file wins
    const auto& keys = *env.host_action_keys;
    CHECK(keys.Matches("tasks.panel.running", ParseKeySpec("ctrl+r").at(0)));
    CHECK(keys.Matches("list.down", ftxui::Event::Character("j")));
    CHECK_FALSE(keys.Matches("list.down", ftxui::Event::ArrowDown));
    CHECK(keys.KeyFor("list.up") == "up");
    bool panel = false;
    bool finder = false;
    for (const auto& entry : env.plugin_views) {
        panel = panel || entry.surface_id == "tasks.panel";
        finder = finder || entry.surface_id == "tasks.find";
    }
    CHECK(panel);
    CHECK(finder);
}

TEST_CASE("every bundled list view shares the list.* keys without a warning",
          "[tui_bootstrap][view_actions]") {
    // Each list view declares ListActions(), and a panel and its finder
    // declare their filters' keys alike: startup used to refuse every one
    // after the first, some 45 warnings left in the terminal on quit.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedPlugins(config_dir.path(),
                {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN, MINIMAL_PROMPT_EDITOR_PLUGIN,
                 MINIMAL_CHAT_VIEW_PLUGIN, MINIMAL_TASKS_VIEW_PLUGIN, MINIMAL_SESSION_VIEW_PLUGIN,
                 MINIMAL_COST_VIEW_PLUGIN, MINIMAL_CHECKLIST_VIEW_PLUGIN});
    std::ofstream(config_dir.path() / "keybindings.json") << R"({"list.down": "j"})";
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    const auto err_path = config_dir.path() / "stderr.txt";
    TuiEnvironment env;
    bool built = false;
    {
        StderrToFile capture(err_path);
        built = BuildTuiEnvironment(client, env);
    }
    REQUIRE(built);
    const std::string err = ReadText(err_path);
    {
        INFO(err);
        CHECK(err.find("declares the action") == std::string::npos);
    }
    std::set<std::string> surfaces;
    for (const auto& entry : env.plugin_views) {
        surfaces.insert(entry.surface_id);
        // Every one it declared is its own: listed, and checked for two on a key.
        for (const auto& action : entry.view->spec().actions) {
            INFO(entry.surface_id << ": " << action.id);
            CHECK(env.view_actions.count(action.id) == 1);
        }
    }
    for (const char* surface : {"tasks.panel", "tasks.find", "unit.tree", "unit.find",
                                "cost.panel", "checklist.panel"}) {
        INFO(surface);
        CHECK(surfaces.count(surface) == 1);
    }
    // One binding for every list: the user's rebinding is what each matches.
    const auto& keys = *env.host_action_keys;
    CHECK(keys.Matches("list.down", ftxui::Event::Character("j")));
    CHECK_FALSE(keys.Matches("list.down", ftxui::Event::ArrowDown));
    CHECK(keys.KeyFor("list.page_down") == "pagedown");
}

TEST_CASE("another plugin's view declaring a taken action id is warned about and refused",
          "[tui_bootstrap][view_actions]") {
    // fixture.panel declares tasks-view's tasks.panel.running, and its own
    // fixture.panel.go on the same key: the first is refused with a warning,
    // so it is not the view's -- no "both bound" line for the pair either.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    // Discovery loads by file name: this one after tasks-view's.
    const auto fixture = config_dir.path() / "zz-fixture-client.so";
    std::filesystem::copy_file(std::filesystem::path(MINIMAL_FIXTURE_DIR) / "fixture-client.so",
                               fixture);
    SeedPlugins(config_dir.path(),
                {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN, MINIMAL_PROMPT_EDITOR_PLUGIN,
                 MINIMAL_CHAT_VIEW_PLUGIN, MINIMAL_TASKS_VIEW_PLUGIN, fixture});
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    const auto err_path = config_dir.path() / "stderr.txt";
    TuiEnvironment env;
    bool built = false;
    {
        StderrToFile capture(err_path);
        built = BuildTuiEnvironment(client, env);
    }
    REQUIRE(built);
    const std::string err = ReadText(err_path);
    INFO(err);
    CHECK(err.find("plugin view 'fixture.panel' declares the action 'tasks.panel.running', "
                   "which plugin view 'tasks.panel' of another plugin already declares -- "
                   "ignored") != std::string::npos);
    CHECK(err.find("are both bound") == std::string::npos);
    CHECK(env.view_actions.count("fixture.panel.go") == 1);
    CHECK(env.keybindings.KeyFor("tasks.panel.running") == "ctrl+r");
}

TEST_CASE("a declared action id is shared only where sharing is meant",
          "[tui_bootstrap][view_actions]") {
    using minimal::client::plugins::DeclaredAction;
    DeclaredActionClaims claims;
    const DeclaredAction up{"list.up", "up", "list: cursor up"};
    // The list widget's ids: every list view, whichever plugin.
    CHECK(claims.Claim(up, "tasks-view", "plugin view 'tasks.panel'").empty());
    CHECK(claims.Claim(up, "cost-view", "plugin view 'cost.panel'").empty());
    // A plugin's own id in another of its views (a panel and its finder).
    const DeclaredAction running{"tasks.panel.running", "ctrl+r", "tasks: running"};
    CHECK(claims.Claim(running, "tasks-view", "plugin view 'tasks.panel'").empty());
    CHECK(claims.Claim(running, "tasks-view", "plugin view 'tasks.find'").empty());
    // Another plugin's id: one key would act for both.
    const std::string taken = claims.Claim(running, "other", "plugin view 'other.panel'");
    CHECK(taken ==
          "plugin view 'other.panel' declares the action 'tasks.panel.running', which plugin "
          "view 'tasks.panel' of another plugin already declares -- ignored");
    CHECK_FALSE(claims.Claim(running, "other", "the 'other' prompt").empty());
    // A shared id holds one default: another is said, not dropped silently.
    const DeclaredAction moved_up{"list.up", "k", "list: cursor up"};
    CHECK(claims.Claim(moved_up, "other", "plugin view 'other.list'") ==
          "plugin view 'other.list' declares the action 'list.up' with the default 'k', which "
          "plugin view 'tasks.panel' declares with 'up' -- ignored");
    const DeclaredAction moved_running{"tasks.panel.running", "ctrl+x", ""};
    CHECK_FALSE(claims.Claim(moved_running, "tasks-view", "plugin view 'tasks.find'").empty());
}

TEST_CASE("a TUI start says which client plugins loaded in the log, not the terminal",
          "[tui_bootstrap]") {
    // Printed to stderr before the screen was taken, a line per plugin stayed
    // in the terminal's scrollback after every quit.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedRequiredPlugins(config_dir.path());
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    const auto err_path = config_dir.path() / "stderr.txt";
    minimal::testing::LogCapture log;
    bool loaded = false;
    {
        // fd 2 into a file for the load alone.
        StderrToFile capture(err_path);
        TuiEnvironment env;
        loaded = LoadClientPluginEnvironment(&client, env, /*announce_loads=*/true);
    }
    REQUIRE(loaded);
    const std::string err = ReadText(err_path);
    CHECK(err.find("loaded") == std::string::npos);
    CHECK(log.Count("client plugin 'consent-prompts' loaded") == 1);
}

TEST_CASE("loading for a print command leaves client-plugins.json as it is",
          "[tui_bootstrap]") {
    // `minimal status-bar` loads the plugins to compose the bar; it rewrote
    // the user's client-plugins.json (discovery's normalized form) as a side
    // effect of printing.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedRequiredPlugins(config_dir.path());
    const auto path = config_dir.path() / "client-plugins.json";
    std::ifstream before_in(path);
    const std::string before((std::istreambuf_iterator<char>(before_in)), std::istreambuf_iterator<char>());
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    {
        TuiEnvironment env;
        REQUIRE(LoadClientPluginEnvironment(&client, env, false, /*write_back=*/false));
    }
    std::ifstream after_in(path);
    const std::string after((std::istreambuf_iterator<char>(after_in)), std::istreambuf_iterator<char>());
    CHECK(after == before);
    {
        TuiEnvironment env;   // the TUI's own load still normalizes it
        REQUIRE(LoadClientPluginEnvironment(&client, env, false));
    }
    std::ifstream normalized_in(path);
    const std::string normalized((std::istreambuf_iterator<char>(normalized_in)),
                                 std::istreambuf_iterator<char>());
    CHECK(normalized != before);
}

TEST_CASE("a client-plugins.json that cannot be looked at is never taken as absent",
          "[tui_bootstrap]") {
    // exists() with its error ignored read "permission denied" as "no
    // file", and the write-back then replaced the user's file with defaults.
    if (::geteuid() == 0) {
        WARN("skipped: running as root, which bypasses POSIX permissions");
        return;
    }
    minimal::testing::TempDir tmp;
    const auto locked = tmp.path() / "locked";
    std::filesystem::create_directories(locked);
    std::ofstream(locked / "client-plugins.json") << "{}";
    std::filesystem::permissions(locked, std::filesystem::perms::none);
    plugins::ClientPluginConfig config;
    std::string contents;
    (void)DiscoverClientPluginCandidates(locked, config, contents);
    std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
    CHECK(config.malformed);   // so nothing rewrites it
}

TEST_CASE("the TUI lists its client plugins, marking the ones it cannot start without",
          "[tui_bootstrap][toggle]") {
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedRequiredPlugins(config_dir.path());
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    TuiEnvironment env;
    REQUIRE(BuildTuiEnvironment(client, env));
    REQUIRE(env.client_plugins.size() == 4);
    for (const auto& plugin : env.client_plugins) {
        INFO(plugin.name);
        CHECK(plugin.loaded);
        CHECK(plugin.enabled_in_file);
        CHECK_FALSE(plugin.provides.empty());
        CHECK_FALSE(plugin.required.empty());   // each holds a slot or core's prompt kinds
        REQUIRE(env.client_plugin_entries.count(plugin.id) == 1);
        CHECK(env.client_plugin_entries.at(plugin.id).file == plugin.id);   // unshared: the file
    }
}

TEST_CASE("BuildTuiEnvironment's highlighter outlives the call and highlights code",
          "[tui_bootstrap]") {
    minimal::testing::TempDir config_dir;
    SeedRequiredPlugins(config_dir.path());
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());

    // The channel is lazy (grpc::CreateChannel does not connect eagerly), and
    // BuildTuiEnvironment never issues an RPC -- it only takes `client`'s
    // address for MakeHostClientApi -- so an unreachable target is fine here.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    TuiEnvironment env;
    REQUIRE(BuildTuiEnvironment(client, env));
    REQUIRE(env.highlighter.has_value());

    // The crash reproduced with ANY info string, including none. This is the
    // literal call from ChatView's render path (via MarkdownRenderer ->
    // Renderer::RenderCode), long after BuildTuiEnvironment's stack frame is
    // gone.
    const ftxui::Elements spans =
        env.highlighter->Highlight("int main() { return 0; }", "cpp");
    CHECK_FALSE(spans.empty());
}

namespace {
using Policy = minimal::plugins::NameTable::Policy;

class StubEngine final : public plugins::MarkdownEngine {
public:
    ftxui::Element Render(std::string_view, const Theme&) const override {
        return ftxui::text("stub engine");
    }
    std::unique_ptr<Stream> MakeStream() const override { return nullptr; }
};

class StubPane final : public plugins::ChatPane {
public:
    ftxui::Element Render(const plugins::ChatFrame&) override { return ftxui::text("stub pane"); }
    void OnAction(std::string_view) override {}
    bool OnMouse(const ftxui::Event&) override { return false; }
    void OnSubmitted() override {}
};

class StubSurface final : public plugins::ChatSurface {
public:
    std::vector<plugins::DeclaredAction> Actions() const override { return {}; }
    std::unique_ptr<plugins::ChatPane> Make(plugins::ChatHost&, const std::string&, const Theme&) override {
        return std::make_unique<StubPane>();
    }
};

bool AnyContains(const std::vector<std::string>& messages, const std::string& needle) {
    for (const auto& m : messages) {
        if (m.find(needle) != std::string::npos) return true;
    }
    return false;
}
}  // namespace

TEST_CASE("the registries close as soon as plugins have loaded, before any plugin view runs",
          "[tui_bootstrap][invariant]") {
    // A plugin's component(), a slot's Actions() or OnTheme run AFTER this:
    // a registration from there was recorded as core's and skipped the
    // collision scan. Loading alone now seals, with the plain-text markdown
    // fallback (core's own registration) already in place.
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedRequiredPlugins(config_dir.path());
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());
    TuiEnvironment env;
    REQUIRE(LoadClientPluginEnvironment(&client, env, /*announce_loads=*/false));
    const auto* engine = env.registries.markdown_engine.get();
    REQUIRE(engine != nullptr);
    const std::string holder = env.registries.markdown_engine.holder();
    env.registries.markdown_engine.SetAttribution("late");
    env.registries.markdown_engine.Register(std::make_unique<StubEngine>());
    CHECK(env.registries.markdown_engine.get() == engine);   // refused: sealed
    CHECK(env.registries.markdown_engine.holder() == holder);
}

TEST_CASE("ResolveClientNames: a duplicate view id is fatal and names both plugins",
          "[tui_bootstrap][names]") {
    // Views and start views share one namespace: a start view colliding with a
    // view is a collision too.
    std::vector<plugins::Attribution> views = {{"a", "files"}};
    std::vector<plugins::Attribution> start_views = {{"b", "files"}};
    const auto names = ResolveClientNames(
        {{"view id", Policy::kName, &views}, {"view id", Policy::kName, &start_views}}, {});
    REQUIRE(names.fatal.size() == 1);
    CHECK(AnyContains(names.fatal, "view id 'files'"));
    CHECK(AnyContains(names.fatal, "'a', 'b'"));
}

TEST_CASE("ResolveClientNames: a claim over a fallback is fine, two fallbacks collide",
          "[tui_bootstrap][names][fallback]") {
    plugins::MessageRendererRegistry messages;
    messages.SetAttribution("chat-renderers");
    messages.RegisterFallback(ChatRowKind::Thinking, std::make_unique<NullMessageRenderer>());
    messages.SetAttribution("mine");
    messages.Register(ChatRowKind::Thinking, std::make_unique<NullMessageRenderer>());
    CHECK(ResolveClientNames({{"message renderer", Policy::kSlot, &messages.attributions()}}, {})
              .fatal.empty());

    messages.SetAttribution("other-bundle");
    messages.RegisterFallback(ChatRowKind::Thinking, std::make_unique<NullMessageRenderer>());
    const auto names =
        ResolveClientNames({{"message renderer", Policy::kSlot, &messages.attributions()}}, {});
    REQUIRE(names.fatal.size() == 1);
    CHECK(AnyContains(names.fatal, "'chat-renderers', 'other-bundle'"));
}

TEST_CASE("ResolveClientNames: aliasing one view resolves the collision", "[tui_bootstrap][names]") {
    std::vector<plugins::Attribution> views = {{"a", "files"}, {"b", "files"}};
    const auto names =
        ResolveClientNames({{"view id", Policy::kName, &views}}, {{"b.files", "files2"}});
    CHECK(names.fatal.empty());
    CHECK(names.warnings.empty());
}

TEST_CASE("ResolveClientNames: a slot is never aliased -- the collision stays fatal",
          "[tui_bootstrap][names][invariant]") {
    // Renaming a display renderer's payload kind would only detach it from
    // the payloads it exists to draw; the alias is refused with a warning.
    std::vector<plugins::Attribution> renderers = {{"a", "diff"}, {"b", "diff"}};
    const auto names = ResolveClientNames({{"display renderer", Policy::kSlot, &renderers}},
                                          {{"b.diff", "diff2"}});
    CHECK(AnyContains(names.fatal, "display renderer 'diff'"));
    CHECK(AnyContains(names.warnings, "'b.diff' names a renderer"));
}

TEST_CASE("two plugins claiming one exclusive slot is fatal at startup, naming both",
          "[tui_bootstrap][names][regression]") {
    // The bug: first registration won with a warning, so which chat view or
    // markdown engine ran depended on load order -- and bundled plugins load
    // first, so a bundled default could never be replaced by enabling another.
    plugins::ClientRegistries registries;
    registries.markdown_engine.SetAttribution("bundled-md");
    registries.markdown_engine.Register(std::make_unique<StubEngine>());
    registries.markdown_engine.SetAttribution("user-md");
    registries.markdown_engine.Register(std::make_unique<StubEngine>());
    registries.markdown_engine.ClearAttribution();

    std::vector<NameFeed> feeds;
    for (const auto& hook : plugins::RegistryHooks(registries)) {
        if (hook.name_space.empty()) continue;
        feeds.push_back({hook.name_space, hook.policy, &hook.registry->attributions()});
    }
    const auto names = ResolveClientNames(feeds, {});
    REQUIRE(names.fatal.size() == 1);
    CHECK(AnyContains(names.fatal, "exclusive slot 'markdown_engine'"));
    CHECK(AnyContains(names.fatal, "'bundled-md', 'user-md'"));
    CHECK(AnyContains(names.fatal, "disable one of the plugins"));

    // One claimant -- and the core default filling an empty slot -- is fine.
    plugins::ClientRegistries single;
    single.chat_surface.SetAttribution("my-chat");
    single.chat_surface.Register(std::make_unique<StubSurface>());
    single.chat_surface.ClearAttribution();
    std::vector<NameFeed> single_feeds;
    for (const auto& hook : plugins::RegistryHooks(single)) {
        if (hook.name_space.empty()) continue;
        single_feeds.push_back({hook.name_space, hook.policy, &hook.registry->attributions()});
    }
    CHECK(ResolveClientNames(single_feeds, {}).fatal.empty());
}

TEST_CASE("ResolveClientNames: an alias naming nothing is a warning", "[tui_bootstrap][names]") {
    std::vector<plugins::Attribution> views = {{"fixture", "main"}};
    const auto names = ResolveClientNames({{"view id", Policy::kName, &views}},
                                          {{"fixture.nonexistent", "x"}});
    CHECK(names.fatal.empty());
    CHECK(AnyContains(names.warnings, "'fixture.nonexistent' names nothing"));
}

// `minimal plugin call` on a name no server plugin has: the client plugins
// load as the TUI loads them and the method runs here. A refusal thrown in
// the dlopen'ed plugin is caught in core as one -- the shared PluginRefusal's
// typeinfo crosses the RTLD_LOCAL boundary -- not reported as a fault.
TEST_CASE("a shell call reaches a client plugin's method; its refusal stays a refusal",
          "[tui_bootstrap][plugin_method]") {
    using Kind = PluginMethodOutcome::Kind;
    SessionClient client("unix:///nonexistent/minimal-tui-bootstrap-test.sock");
    minimal::testing::TempDir config_dir;
    SeedPlugins(config_dir.path(), {MINIMAL_UI_KIT_PLUGIN, MINIMAL_CONSENT_PROMPTS_PLUGIN,
                                    MINIMAL_PROMPT_EDITOR_PLUGIN, MINIMAL_CHAT_VIEW_PLUGIN,
                                    MINIMAL_SESSION_EXPORT_PLUGIN});
    ScopedEnv config_override("MINIMAL_CONFIG_DIR", config_dir.path().c_str());

    CHECK(CallClientPluginMethod(&client, "no-such-plugin", "export", "{}").kind ==
          Kind::kNoPlugin);

    const auto unknown = CallClientPluginMethod(&client, "session-export", "nope", "{}");
    CHECK(unknown.kind == Kind::kRefused);
    CHECK(unknown.text.find("no call 'nope'") != std::string::npos);

    const auto no_id = CallClientPluginMethod(&client, "session-export", "export", "{}");
    CHECK(no_id.kind == Kind::kRefused);
    CHECK(no_id.text.find("session_id") != std::string::npos);

    // No server behind the socket: the read fails, and says which session.
    const auto unread =
        CallClientPluginMethod(&client, "session-export", "export", R"({"session_id": "s1"})");
    CHECK(unread.kind == Kind::kRefused);
    CHECK(unread.text.find("could not read session s1") != std::string::npos);
}
