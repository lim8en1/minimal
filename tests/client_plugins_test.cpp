// E5 client extension seams: registry semantics, the loader over a REAL .so
// (dlopen'd, like the server fixtures -- symbol lookup and tag rejection are
// invisible to a mock), discovery round-trips, the attention block, the md4c
// default engine's streaming contract, theme sections, and the ui.json /
// keybindings seams.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <optional>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <future>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/client/keybindings.hpp"
#include "minimal/client/plugins/client_plugin_loader.hpp"
#include "minimal/client/plugins/core_registrations.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/ui_policy.hpp"
#include "markdown_renderer.hpp"
#include "md4c_engine.hpp"
#include "syntax_grammars.hpp"
#include "prompt_editor_factory.hpp"
#include "ui_kit.hpp"
#include "minimal/client/view/status_bar.hpp"
#include "minimal/client/plugins/plugin_discovery.hpp"
#include "minimal/client/render/syntax_highlighter.hpp"
#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/ui_config.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/sdk/rebuilding.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"

#ifndef MINIMAL_FIXTURE_DIR
#error "MINIMAL_FIXTURE_DIR must name the built fixture directory"
#endif

using namespace minimal;
using namespace minimal::client;
using namespace minimal::client::plugins;
using minimal::testing::TempDir;

namespace {

// Renders one element to text so engine/stream output is assertable without
// the "FTXUI snapshot" anti-pattern: this asserts CONTENT a plugin handed us,
// not visual layout.
std::string ToText(const ftxui::Element& element) {
    ftxui::Screen screen(80, 20);
    ftxui::Render(screen, element);
    std::string out = screen.ToString();
    // Screen::ToString separates rows with \r\n, so both halves get trimmed.
    while (!out.empty() &&
           (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
}

std::string FixturePath(const std::string& name) {
    return (std::filesystem::path(MINIMAL_FIXTURE_DIR) / name).string();
}

struct LoadedFixtures {
    ClientRegistries registries;
    AttentionState attention;
    std::vector<PluginRecord> records;

    // NAMED locals, not inline temporaries: a plugin captures the sink/api
    // pointers from its registration context and uses them AFTER LoadAll --
    // a temporary destroyed at the end of the loader-constructor expression
    // left every post-load seam call a use-after-free (the same bug RunTui
    // had; see the attention-seam test below, which exercises post-load use).
    // Null client: the api's documented no-offer behavior.
    std::unique_ptr<AttentionSink> attention_sink;
    std::unique_ptr<ClientApi> client_api;
    std::unique_ptr<FocusProvider> focus_provider;
    std::unique_ptr<WidgetKit> widgets;  // the host's proxy over registries.widget_kit
    std::unique_ptr<HostActionQueue> actions;

    // `candidates` loaded against fresh registries. unique_ptr, not a value:
    // AttentionState holds a mutex, so the struct cannot move, and NRVO still
    // requires a movable return type.
    static std::unique_ptr<LoadedFixtures> Load(const std::vector<PluginCandidate>& candidates) {
        auto f = std::make_unique<LoadedFixtures>();
        f->attention_sink = MakeHostAttentionSink(&f->attention);
        f->client_api = MakeHostClientApi(nullptr);
        f->focus_provider = MakeHostFocusProvider();
        f->widgets = MakeHostWidgetKit(f->registries.widget_kit);
        auto* host_ui = static_cast<HostFocusProvider*>(f->focus_provider.get());
        f->actions = std::make_unique<HostActionQueue>(host_ui);
        ClientPluginLoader loader(f->registries, {.attention = f->attention_sink.get(),
                                                  .client_api = f->client_api.get(),
                                                  .focus = f->focus_provider.get(),
                                                  .ui = host_ui,
                                                  .widgets = f->widgets.get(),
                                                  .actions = f->actions.get()});
        f->records = loader.LoadAll(candidates);
        // The kit slot is required (the bundled ui-kit fills it in a real
        // TUI): a test loading other plugins fills it the same way.
        if (f->registries.widget_kit.empty()) {
            f->registries.widget_kit.SetAttribution("ui-kit");
            f->registries.widget_kit.Register(std::make_unique<minimal::client::ui_kit::UiKit>());
            f->registries.widget_kit.ClearAttribution();
        }
        if (f->registries.prompt_editor.empty()) {
            f->registries.prompt_editor.SetAttribution("prompt-editor");
            f->registries.prompt_editor.Register(
                std::make_unique<minimal::client::prompt_editor::Factory>());
            f->registries.prompt_editor.ClearAttribution();
        }
        return f;
    }
};

PluginCandidate Candidate(const std::string& file, nlohmann::json config = {}) {
    return PluginCandidate{FixturePath(file), Provenance::Bundled, /*enabled=*/true,
                           std::move(config)};
}

// Minimal in-test implementations for registry-semantics tests.
class StubMessageRenderer final : public MessageRenderer {
public:
    ftxui::Element Render(const ChatRow&, const Theme&,
                          const RowRenderContext&) const override {
        return ftxui::text("stub");
    }
};

class StubPane final : public ChatPane {
public:
    ftxui::Element Render(const ChatFrame&) override { return ftxui::text("stub pane"); }
    void OnAction(std::string_view) override {}
    bool OnMouse(const ftxui::Event&) override { return false; }
    void OnSubmitted() override {}
};

class StubSurface final : public ChatSurface {
public:
    std::vector<DeclaredAction> Actions() const override { return {}; }
    std::unique_ptr<ChatPane> Make(ChatHost&, const std::string&, const Theme&) override {
        return std::make_unique<StubPane>();
    }
};

class StubEngine final : public MarkdownEngine {
public:
    ftxui::Element Render(std::string_view, const Theme&) const override {
        return ftxui::text("stub engine");
    }
    std::unique_ptr<Stream> MakeStream() const override { return nullptr; }
};

class StubStartView final : public StartView {
public:
    explicit StubStartView(std::string id) : id_(std::move(id)) {}
    const ViewSpec& spec() const override { return spec_; }
    ftxui::Element Render(const std::string& session_id, const Theme&) const override {
        return ftxui::text("stub start:" +
                           (session_id.empty() ? std::string("(empty)") : session_id));
    }

private:
    std::string id_;
    ViewSpec spec_{id_, "Stub Start"};
};

}  // namespace

TEST_CASE("registries: first claimant wins, duplicates are recorded not applied",
          "[client_plugins]") {
    MessageRendererRegistry registry;
    registry.SetAttribution("plugin-a");
    registry.Register(ChatRowKind::Thinking, std::make_unique<StubMessageRenderer>());
    registry.SetAttribution("plugin-b");
    registry.Register(ChatRowKind::Thinking, std::make_unique<StubMessageRenderer>());

    REQUIRE(registry.attributions().size() == 2);
    CHECK(registry.attributions()[0].plugin_name == "plugin-a");
    CHECK(registry.attributions()[1].plugin_name == "plugin-b");
    CHECK(registry.PluginClaimed(ChatRowKind::Thinking));
    // The active renderer is still the FIRST claimant's: presentation must not
    // depend on plugin load order (the collision rule's whole point).
    CHECK(registry.Find(ChatRowKind::Thinking) != nullptr);
}

TEST_CASE("registries: a fallback yields to a claim of its key, without colliding",
          "[client_plugins][fallback]") {
    MessageRendererRegistry messages;
    messages.SetAttribution("chat-renderers");
    auto fallback = std::make_unique<StubMessageRenderer>();
    const auto* fallback_ptr = fallback.get();
    messages.RegisterFallback(ChatRowKind::Thinking, std::move(fallback));
    CHECK(messages.Find(ChatRowKind::Thinking) == fallback_ptr);
    CHECK_FALSE(messages.PluginClaimed(ChatRowKind::Thinking));   // a fallback is no claim

    messages.SetAttribution("my-thinking");
    auto claim = std::make_unique<StubMessageRenderer>();
    const auto* claim_ptr = claim.get();
    messages.Register(ChatRowKind::Thinking, std::move(claim));
    CHECK(messages.Find(ChatRowKind::Thinking) == claim_ptr);
    CHECK(messages.PluginClaimed(ChatRowKind::Thinking));
    // Recorded under different keys: the collision scan sees no duplicate.
    REQUIRE(messages.attributions().size() == 2);
    CHECK(messages.attributions()[0].original_name != messages.attributions()[1].original_name);

    // The claimant gone (a failed load rolled back): the fallback stands again.
    messages.RemoveByAttribution("my-thinking");
    CHECK(messages.Find(ChatRowKind::Thinking) == fallback_ptr);
    messages.RemoveByAttribution("chat-renderers");
    CHECK(messages.Find(ChatRowKind::Thinking) == nullptr);
}

TEST_CASE("additive registries: fallbacks yield too, and roll back per plugin",
          "[client_plugins][fallback]") {
    StartViewRegistry registry;
    registry.SetAttribution("bundled");
    registry.RegisterFallback(std::make_unique<StubStartView>("stub.start"));
    CHECK(registry.Find("stub.start") != nullptr);
    CHECK_FALSE(registry.Claimed("stub.start"));
    CHECK(registry.All().empty());   // All() lists claims only
    registry.SetAttribution("mine");
    registry.Register(std::make_unique<StubStartView>("stub.start"));
    CHECK(registry.Claimed("stub.start"));
    CHECK(registry.Find("stub.start") == registry.All().front().get());
    registry.RemoveByAttribution("mine");
    CHECK_FALSE(registry.Claimed("stub.start"));
    CHECK(registry.Find("stub.start") != nullptr);   // the fallback again
}

TEST_CASE("additive registries: owners() stays aligned with All() past fallbacks",
          "[client_plugins][fallback]") {
    // attributions() interleaves fallbacks with claims, so indexing it by an
    // All() index (the view bootstrap did) named the wrong plugin for every
    // claim after a fallback.
    StartViewRegistry registry;
    registry.SetAttribution("first");
    registry.Register(std::make_unique<StubStartView>("a"));
    registry.SetAttribution("bundled");
    registry.RegisterFallback(std::make_unique<StubStartView>("b"));
    registry.SetAttribution("second");
    registry.Register(std::make_unique<StubStartView>("c"));
    registry.SetAttribution("third");
    registry.Register(std::make_unique<StubStartView>("d"));
    REQUIRE(registry.All().size() == 3);
    CHECK(registry.owners() == std::vector<std::string>{"first", "second", "third"});
    registry.RemoveByAttribution("second");
    REQUIRE(registry.All().size() == 2);
    CHECK(registry.owners() == std::vector<std::string>{"first", "third"});
    CHECK(registry.surfaces() == std::vector<std::string>{"a", "d"});
}

TEST_CASE("additive registries: a claim keyed like a fallback is still a claim",
          "[client_plugins][fallback]") {
    // Fallback-ness was read off a "fallback:" key prefix, and keys are the
    // plugins' own strings: a CLAIM keyed "fallback:x" was skipped as a
    // fallback, so a rollback realigned the claims wrongly and dropped
    // another plugin's live entry.
    StartViewRegistry registry;
    registry.SetAttribution("odd");
    registry.Register(std::make_unique<StubStartView>("fallback:x"));
    registry.SetAttribution("bundled");
    registry.RegisterFallback(std::make_unique<StubStartView>("y"));
    registry.SetAttribution("other");
    registry.Register(std::make_unique<StubStartView>("z"));
    registry.RemoveByAttribution("bundled");
    REQUIRE(registry.All().size() == 2);
    CHECK(registry.surfaces() == std::vector<std::string>{"fallback:x", "z"});
    CHECK(registry.owners() == std::vector<std::string>{"odd", "other"});
    CHECK(registry.Find("z") != nullptr);

    registry.ApplyAliases({{minimal::plugins::StableIdentity("other", "z"), "renamed"}});
    CHECK(registry.surfaces() == std::vector<std::string>{"fallback:x", "renamed"});
}

TEST_CASE("start view registry: additive, attributed, id-addressable", "[client_plugins]") {
    StartViewRegistry registry;
    registry.SetAttribution("plugin-a");
    registry.Register(std::make_unique<StubStartView>("stub.start"));
    registry.SetAttribution("plugin-b");
    registry.Register(std::make_unique<StubStartView>("stub.start.two"));

    // Additive: BOTH render (registration order), unlike the exclusive slots.
    REQUIRE(registry.All().size() == 2);
    REQUIRE(registry.attributions().size() == 2);
    CHECK(registry.attributions()[0].plugin_name == "plugin-a");
    CHECK(registry.attributions()[0].original_name == "stub.start");
    CHECK(registry.attributions()[1].plugin_name == "plugin-b");
    CHECK(registry.attributions()[1].original_name == "stub.start.two");
    CHECK(registry.Find("stub.start") != nullptr);
    CHECK(registry.Find("stub.start.two") != nullptr);
    CHECK(registry.Find("nothing") == nullptr);

    // The per-render session context travels with the call -- the mechanism a
    // per-session random banner keys on.
    const auto rendered = ToText(registry.Find("stub.start")->Render("sess-9",
                                                                    Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor)));
    CHECK(rendered.find("sess-9") != std::string::npos);
    CHECK(ToText(registry.Find("stub.start")->Render("", Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor))) ==
          "stub start:(empty)");
}

TEST_CASE("AdditiveRegistry: an alias renames the surface Find answers to",
          "[client_plugins][registries][names]") {
    StartViewRegistry registry;
    registry.SetAttribution("a");
    registry.Register(std::make_unique<StubStartView>("files"));
    registry.SetAttribution("b");
    registry.Register(std::make_unique<StubStartView>("files"));
    registry.Register(std::make_unique<StubStartView>("other"));
    registry.ClearAttribution();

    registry.ApplyAliases({{"b.files", "files2"}, {"nobody.x", "y"}});
    CHECK(registry.surfaces() == std::vector<std::string>{"files", "files2", "other"});
    // Both colliding views are reachable, each under its own surface.
    CHECK(registry.Find("files") == registry.All()[0].get());
    CHECK(registry.Find("files2") == registry.All()[1].get());
    // The canonical id is unchanged: the plugin's own code still names "files".
    CHECK(registry.All()[1]->spec().id == "files");

    // Rollback keeps surfaces aligned with the entries that remain.
    registry.RemoveByAttribution("a");
    CHECK(registry.surfaces() == std::vector<std::string>{"files2", "other"});
    CHECK(registry.Find("files") == nullptr);
    CHECK(registry.Find("other") == registry.All()[1].get());
}

TEST_CASE("AdditiveRegistry: an alias never renames a core registration",
          "[client_plugins][registries][names]") {
    // ".<name>" is reported as naming core and ignored (RouteAliases): the
    // registry must not rename core's entry all the same.
    StartViewRegistry registry;
    registry.ClearAttribution();
    registry.Register(std::make_unique<StubStartView>("files"));  // core's
    registry.SetAttribution("a");
    registry.Register(std::make_unique<StubStartView>("other"));
    registry.ClearAttribution();

    registry.ApplyAliases({{minimal::plugins::StableIdentity("", "files"), "renamed"},
                           {"a.other", "other2"}});
    CHECK(registry.surfaces() == std::vector<std::string>{"files", "other2"});
    CHECK(registry.Find("files") == registry.All()[0].get());
}

TEST_CASE("a plugin's bound HostUi stamps its name on view requests",
          "[client_plugins][names]") {
    auto provider = minimal::client::plugins::MakeHostFocusProvider();
    HostUi* bound = provider->UiFor("b");
    CHECK(provider->UiFor("b") == bound);  // one per plugin, stable
    bound->ShowView("files");
    provider->ShowView("files2");          // the shared seam: a surface request
    const auto requests = provider->TakeViewRequests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].plugin == "b");
    CHECK(requests[0].view_id == "files");
    CHECK(requests[1].plugin.empty());
}

TEST_CASE("AdditiveRegistry: attribution, first-wins Find, rollback, seal",
          "[client_plugins][registries]") {
    StartViewRegistry registry;
    registry.Register(std::make_unique<StubStartView>("core.start"));   // no window: core
    registry.SetAttribution("a");
    registry.Register(std::make_unique<StubStartView>("dup"));
    registry.Register(nullptr);                                         // ignored
    registry.Register(std::make_unique<StubStartView>(""));             // empty key: ignored
    registry.SetAttribution("b");
    registry.Register(std::make_unique<StubStartView>("dup"));
    registry.Register(std::make_unique<StubStartView>("b.only"));
    registry.ClearAttribution();

    REQUIRE(registry.attributions().size() == 4);
    CHECK(registry.attributions()[0].plugin_name.empty());
    CHECK(registry.attributions()[1].plugin_name == "a");
    CHECK(registry.attributions()[2].plugin_name == "b");
    // A duplicate key is kept (the collision scan's input); Find answers
    // with the first registration.
    CHECK(registry.Find("dup") == registry.All()[1].get());

    // Rollback strips only b's entries, keeping the rest index-aligned.
    registry.RemoveByAttribution("b");
    REQUIRE(registry.All().size() == 2);
    REQUIRE(registry.attributions().size() == 2);
    CHECK(registry.Find("b.only") == nullptr);
    CHECK(registry.All()[1]->spec().id == "dup");
    CHECK(registry.attributions()[1].plugin_name == "a");

    registry.Seal();
    registry.SetAttribution("late");
    registry.Register(std::make_unique<StubStartView>("late.start"));
    CHECK(registry.Find("late.start") == nullptr);
    CHECK(registry.attributions().size() == 2);
}

TEST_CASE("ExclusiveSlot: one holder, every claimant recorded, rollback, seal",
          "[client_plugins][registries]") {
    MarkdownEngineRegistry slot;
    CHECK_FALSE(slot.held());
    slot.SetAttribution("first");
    slot.Register(std::make_unique<StubEngine>());
    slot.SetAttribution("second");
    slot.Register(std::make_unique<StubEngine>());   // warns; recorded for the collision scan
    REQUIRE(slot.held());
    CHECK(slot.holder() == "first");
    REQUIRE(slot.attributions().size() == 2);
    CHECK(slot.attributions()[0].original_name == "markdown_engine");
    CHECK(slot.attributions()[1].plugin_name == "second");
    CHECK(slot.attributions()[1].original_name == "markdown_engine");

    slot.RemoveByAttribution("second");   // drops its claim; the holder stays
    CHECK(slot.held());
    CHECK(slot.attributions().size() == 1);
    slot.RemoveByAttribution("first");
    CHECK_FALSE(slot.held());
    CHECK(slot.get() == nullptr);
    CHECK(slot.attributions().empty());

    slot.Seal();
    slot.SetAttribution("late");
    slot.Register(std::make_unique<StubEngine>());
    CHECK_FALSE(slot.held());
}

TEST_CASE("ExclusiveSlot: the holder rolled back, the claim it beat holds the slot",
          "[client_plugins][registries]") {
    // The loser's candidate was discarded: the holder's later hook throwing
    // left the slot empty with the loser still recorded -- no collision, and
    // a required slot refusing startup with nothing to say why.
    MarkdownEngineRegistry slot;
    slot.SetAttribution("first");
    slot.Register(std::make_unique<StubEngine>());
    slot.SetAttribution("second");
    auto second = std::make_unique<StubEngine>();
    const auto* second_ptr = second.get();
    slot.Register(std::move(second));
    slot.RemoveByAttribution("first");
    REQUIRE(slot.held());
    CHECK(slot.holder() == "second");
    CHECK(slot.get() == second_ptr);
}

TEST_CASE("MessageRendererRegistry: a rolled-back winner leaves the claim it beat, and no entry unrecorded",
          "[client_plugins][registries]") {
    MessageRendererRegistry messages;
    messages.SetAttribution("a");
    messages.Register(ChatRowKind::Thinking, std::make_unique<StubMessageRenderer>());
    messages.SetAttribution("b");
    auto b = std::make_unique<StubMessageRenderer>();
    const auto* b_ptr = b.get();
    messages.Register(ChatRowKind::Thinking, std::move(b));
    // a's later hook threw: b's claim stands (it was discarded, leaving the
    // kind unclaimed though b was recorded).
    messages.RemoveByAttribution("a");
    CHECK(messages.Find(ChatRowKind::Thinking) == b_ptr);
    CHECK(messages.PluginClaimed(ChatRowKind::Thinking));
    // A later claimant rolled back takes its renderer with it (with b's
    // record first for the kind, it was left live with no record at all).
    messages.SetAttribution("c");
    messages.Register(ChatRowKind::Thinking, std::make_unique<StubMessageRenderer>());
    messages.RemoveByAttribution("b");
    messages.RemoveByAttribution("c");
    CHECK(messages.Find(ChatRowKind::Thinking) == nullptr);
    CHECK_FALSE(messages.PluginClaimed(ChatRowKind::Thinking));
    CHECK(messages.attributions().empty());
}

TEST_CASE("exclusive registries: the first claimant holds until startup refuses the second",
          "[client_plugins]") {
    ChatSurfaceRegistry surfaces;
    surfaces.SetAttribution("first");
    surfaces.Register(std::make_unique<StubSurface>());
    REQUIRE(surfaces.held());

    MarkdownEngineRegistry engines;
    engines.SetAttribution("first");
    engines.Register(std::make_unique<StubEngine>());
    CHECK(engines.held());
    engines.SetAttribution("second");
    engines.Register(std::make_unique<StubEngine>());
    CHECK(engines.holder() == "first");
    // Both are recorded: the startup collision scan names them (tui_bootstrap_test).
    CHECK(engines.attributions().size() == 2);
    // The FIRST engine is still the active one (the second only waits).
    CHECK(ToText(engines.get()->Render("x", Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor))) == "stub engine");
}

namespace {

// A kit whose every widget says so -- enough to tell whose kit drew.
class StubKit final : public WidgetKit {
public:
    ftxui::Component FilterableMenuModal(std::function<std::vector<MenuRow>(const std::string&)>,
                                         const FilterableMenuSpec&, FilterableMenuCallbacks,
                                         const Theme&) const override {
        return ftxui::Renderer([] { return ftxui::text("stub menu"); });
    }
    ftxui::Component SchemaForm(std::function<SchemaFormState()>, SchemaFormCallbacks,
                                const Theme&) const override {
        return ftxui::Renderer([] { return ftxui::text("stub form"); });
    }
    ftxui::Element ModalFrame(const Theme&, const std::string&, ftxui::Elements, ftxui::Elements,
                              const std::string&, ModalAccent) const override {
        return ftxui::text("stub frame");
    }
    ftxui::Element ModalRule(const Theme&) const override { return ftxui::text("stub rule"); }
    ftxui::Component ModelSelector(ModelSelectorSpec, ModelSelectorCallbacks,
                                   const Theme&) const override {
        return ftxui::Renderer([] { return ftxui::text("stub selector"); });
    }
    ftxui::Component ListView(std::shared_ptr<ListModel>, ListViewSpec, ListViewCallbacks,
                              const Theme&) const override {
        return ftxui::Renderer([] { return ftxui::text("stub list"); });
    }
    ftxui::Component ListFinder(std::shared_ptr<ListModel>, ListViewSpec, ListViewCallbacks,
                                const Theme&) const override {
        return ftxui::Renderer([] { return ftxui::text("stub finder"); });
    }
};

}  // namespace

TEST_CASE("the widget kit: whichever plugin holds the slot draws for every view; it is required",
          "[client_plugins][widget_kit]") {
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    WidgetKitRegistry slot;
    const auto widgets = MakeHostWidgetKit(slot);
    // During registration the slot is empty: the proxy refuses (the plugin's
    // guard contains it), it does not crash.
    CHECK_THROWS_AS(widgets->ModalRule(theme), std::logic_error);

    slot.SetAttribution("my-kit");
    slot.Register(std::make_unique<StubKit>());
    slot.ClearAttribution();
    CHECK(slot.holder() == "my-kit");
    CHECK(ToText(widgets->ModalRule(theme)) == "stub rule");
    CHECK(ToText(widgets->ModalFrame(theme, "t", {}, {}, "", ModalAccent::Focus)) == "stub frame");

    // Core has no kit (or editor) of its own any more: the slots are ones the
    // TUI cannot start without, and the only required ones.
    ClientRegistries registries;
    std::vector<std::string> required;
    for (const auto& hook : RegistryHooks(registries)) {
        if (hook.required) required.emplace_back(hook.label);
    }
    CHECK(required == std::vector<std::string>{"chat_surface", "widget_kit", "prompt_editor"});
    CHECK(registries.widget_kit.empty());
}

#ifndef MINIMAL_UI_KIT_PLUGIN
#error "MINIMAL_UI_KIT_PLUGIN must name the built ui-kit plugin"
#endif

TEST_CASE("the bundled ui-kit plugin fills the widget-kit slot", "[client_plugins][widget_kit]") {
    const auto fixtures = LoadedFixtures::Load(
        {PluginCandidate{MINIMAL_UI_KIT_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    CHECK(fixtures->registries.widget_kit.holder() == "ui-kit");
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    CHECK(ToText(fixtures->widgets->ModalFrame(theme, "kit frame", {ftxui::text("row")}, {}, "", ModalAccent::Focus))
              .find("kit frame") != std::string::npos);
}

#ifndef MINIMAL_PROMPT_EDITOR_PLUGIN
#error "MINIMAL_PROMPT_EDITOR_PLUGIN must name the built prompt-editor plugin"
#endif

TEST_CASE("the bundled prompt-editor plugin fills the prompt-editor slot",
          "[client_plugins][prompt_editor]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_PROMPT_EDITOR_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    CHECK(fixtures->registries.prompt_editor.holder() == "prompt-editor");
}

#ifndef MINIMAL_CONSENT_PROMPTS_PLUGIN
#error "MINIMAL_CONSENT_PROMPTS_PLUGIN must name the built consent-prompts plugin"
#endif

TEST_CASE("the bundled consent-prompts plugin renders core's two prompt kinds",
          "[client_plugins][prompts]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_CONSENT_PROMPTS_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    CHECK(fixtures->registries.prompt_renderers.Find("permission") != nullptr);
    CHECK(fixtures->registries.prompt_renderers.Find("confirmation") != nullptr);
}

namespace {

// The TUI's half of HostActions, recording what was applied to it.
class RecordingActions final : public HostActions {
public:
    void InsertPrompt(const std::string& text) override { inserted.push_back(text); }
    void SetTheme(const std::string& name) override { themes.push_back(name); }
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override {}
    void OpenSession(const std::string&, bool) override {}
    void SelectMember(const std::string&) override {}
    void SetClientPluginEnabled(const std::string& id, bool enabled,
                                std::function<void(const std::string&)> done) override {
        toggles.emplace_back(id, enabled);
        if (done) done(refusal);
    }
    std::string refusal;   // what the next toggle answers ("" = done)
    std::vector<std::string> inserted;
    std::vector<std::string> themes;
    std::vector<std::pair<std::string, bool>> toggles;
};

class CountingUi final : public HostUi {
public:
    void RequestRedraw() override { ++redraws; }
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    int redraws = 0;
};

}  // namespace

TEST_CASE("host actions: queued from any thread, applied to the TUI in order, with a redraw",
          "[client_plugins][host_actions]") {
    CountingUi ui;
    HostActionQueue queue(&ui);
    std::thread worker([&] { queue.InsertPrompt("/first "); });
    worker.join();
    queue.InsertPrompt("/second ");
    queue.SetTheme("light");
    CHECK(ui.redraws == 3);  // one frame asked for per verb

    RecordingActions tui;
    queue.ApplyTo(tui);
    CHECK(tui.inserted == std::vector<std::string>{"/first ", "/second "});
    CHECK(tui.themes == std::vector<std::string>{"light"});
    queue.ApplyTo(tui);  // drained: nothing applies twice
    CHECK(tui.inserted.size() == 2);
}

TEST_CASE("host actions: a throwing plugin callback drops that action, not the rest",
          "[client_plugins][host_actions]") {
    HostActionQueue queue(nullptr);
    queue.SetClientPluginEnabled("p", false, [](const std::string&) {
        throw std::runtime_error("plugin's done threw");
    });
    queue.InsertPrompt("/after ");
    RecordingActions tui;
    CHECK_NOTHROW(queue.ApplyTo(tui));
    CHECK(tui.toggles.size() == 1);
    CHECK(tui.inserted == std::vector<std::string>{"/after "});
}

TEST_CASE("WriteAllToFd waits out a full non-blocking fd, and gives up on one that stays full",
          "[client_plugins][host_actions]") {
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    REQUIRE(::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK) == 0);
    // Fill the pipe: the next write answers EAGAIN.
    const std::string chunk(4096, 'x');
    while (::write(fds[1], chunk.data(), chunk.size()) > 0) {
    }
    REQUIRE(errno == EAGAIN);

    // Nobody reads: a bounded wait, then false -- not a spin forever.
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(WriteAllToFd(fds[1], "osc52"));
    CHECK(std::chrono::steady_clock::now() - start < kTerminalWriteStall * 4);

    // A reader makes room meanwhile (one read: a second would block on the
    // drained pipe): every byte goes out.
    std::thread reader([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::string sink(chunk.size(), '\0');
        [[maybe_unused]] const auto got = ::read(fds[0], sink.data(), sink.size());
    });
    CHECK(WriteAllToFd(fds[1], "osc52"));
    reader.join();
    ::close(fds[0]);
    ::close(fds[1]);
}

TEST_CASE("WriteAllToFd bounds a full BLOCKING fd too, as a terminal's normally is",
          "[client_plugins][host_actions]") {
    // The stall bound was enforced only on EAGAIN, which a blocking fd never
    // answers: the write sat in the kernel for as long as nobody read.
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    const int flags = ::fcntl(fds[1], F_GETFL, 0);
    REQUIRE(::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0);
    const std::string chunk(4096, 'x');
    while (::write(fds[1], chunk.data(), chunk.size()) > 0) {
    }
    REQUIRE(errno == EAGAIN);
    REQUIRE(::fcntl(fds[1], F_SETFL, flags) == 0);   // blocking again, and full

    auto write = std::async(std::launch::async, [&] { return WriteAllToFd(fds[1], "osc52"); });
    const bool returned =
        write.wait_for(kTerminalWriteStall * 10) == std::future_status::ready;
    if (!returned) {
        // Unblock the stuck write so the test can end, then fail.
        std::string sink(chunk.size(), '\0');
        [[maybe_unused]] const auto got = ::read(fds[0], sink.data(), sink.size());
    }
    const bool wrote = write.get();
    CHECK(returned);
    CHECK_FALSE(wrote);
    ::close(fds[0]);
    ::close(fds[1]);
}

TEST_CASE("WriteAllToFd's stall bound is one deadline, not one per drained byte",
          "[client_plugins][host_actions]") {
    // A tty draining a trickle restarted the wait on every EAGAIN: the UI
    // thread's total pause had no bound while the reader kept nibbling.
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    REQUIRE(::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK) == 0);
    std::atomic<bool> done{false};
    std::thread trickle([&] {
        std::string sink(256, '\0');
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            [[maybe_unused]] const auto got = ::read(fds[0], sink.data(), sink.size());
        }
    });
    const std::string big(8 * 1024 * 1024, 'x');   // far more than the trickle drains in time
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(WriteAllToFd(fds[1], big));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    done = true;
    trickle.join();
    ::close(fds[0]);
    ::close(fds[1]);
    CHECK(elapsed >= kTerminalWriteStall);
    CHECK(elapsed < kTerminalWriteStall * 2);
}

TEST_CASE("host reads answer empty until the TUI attaches them, then through every plugin's ui",
          "[client_plugins][host_actions]") {
    auto provider = MakeHostFocusProvider();
    HostUi* bound = provider->UiFor("some-plugin");
    CHECK(bound->KeyBindings().empty());
    CHECK(bound->CommandCatalog().empty());
    CHECK_FALSE(bound->LastKeyAt().has_value());
    const auto typed_at = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    provider->AttachReads(
        {.key_bindings = [] { return std::vector<KeyBindingInfo>{{"tab.next", "alt+down", "next tab", "tabs", 0}}; },
         .command_catalog = [] { return std::vector<CommandCatalogEntry>{{.name = "cost"}}; },
         .client_plugins = [] { return std::vector<ClientPluginInfo>{{.id = "x.so", .name = "x"}}; },
         .last_key = [typed_at] {
             return std::optional<std::chrono::steady_clock::time_point>(typed_at);
         }});
    REQUIRE(bound->KeyBindings().size() == 1);
    // The consent prompts' typing guard reads the editor's keys through it.
    CHECK(bound->LastKeyAt() == std::optional<std::chrono::steady_clock::time_point>(typed_at));
    // Every read reaches a plugin through its own bound ui, not just the
    // provider: a forward missing there answered the interface's empty default.
    REQUIRE(bound->ClientPlugins().size() == 1);
    CHECK(bound->ClientPlugins()[0].name == "x");
    CHECK(bound->KeyBindings()[0].key == "alt+down");
    REQUIRE(provider->CommandCatalog().size() == 1);
    CHECK(provider->CommandCatalog()[0].name == "cost");

    // Detach drops them with app_: they reach into the TUI's own members,
    // which unwind before the plugins (and their threads) do.
    provider->Detach();
    CHECK(bound->KeyBindings().empty());
    CHECK(provider->CommandCatalog().empty());
    CHECK_FALSE(bound->LastKeyAt().has_value());
    CHECK(provider->Activity() != nullptr);  // the interface's "no tabs", never null
    CHECK(provider->Activity()->tabs.empty());
}

TEST_CASE("a plugin's saved state stays in the state dir and never throws",
          "[client_plugins][host_actions]") {
    // The file is <state dir>/<plugin name>.json: a name like "../escape"
    // wrote outside the state dir, and a state holding invalid UTF-8 threw
    // json::type_error out of SaveState into the view that called it.
    const auto root = std::filesystem::temp_directory_path() /
                      ("minimal-plugin-state-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    auto provider = MakeHostFocusProvider();
    provider->SetStateDir(root / "state");

    HostUi* good = provider->UiFor("good");
    CHECK(good->SaveState(nlohmann::json{{"a", 1}}));
    CHECK(good->LoadState() == nlohmann::json{{"a", 1}});

    HostUi* escaping = provider->UiFor("../escape");
    CHECK_FALSE(escaping->SaveState(nlohmann::json{{"a", 1}}));
    CHECK_FALSE(std::filesystem::exists(root / "escape.json"));
    CHECK(escaping->LoadState().is_null());

    bool saved = true;
    CHECK_NOTHROW(saved = good->SaveState(nlohmann::json{{"a", "bad\xff"}}));
    CHECK_FALSE(saved);
    CHECK(good->LoadState() == nlohmann::json{{"a", 1}});   // the last good state stands

    // A corrupt file reads as no state: null, not the parser's `discarded`.
    std::ofstream(root / "state" / "good.json") << "{not json";
    CHECK(good->LoadState().is_null());
    std::filesystem::remove_all(root);
}

TEST_CASE("attention state: plugin raise wins until cleared", "[client_plugins]") {
    AttentionState attention;
    CHECK_FALSE(attention.TabRaised("s1"));
    attention.RaiseTab("s1");
    attention.RaiseTab("s2");
    CHECK(attention.TabRaised("s1"));
    CHECK(attention.TabRaised("s2"));
    CHECK(attention.RaisedTabs().size() == 2);
    attention.ClearTab("s1");
    CHECK_FALSE(attention.TabRaised("s1"));
    CHECK(attention.TabRaised("s2"));
}

TEST_CASE("the client loader verifies the ABI tag before any plugin code runs",
          "[client_plugins][loader][invariant]") {
    // fixture-client-bad-abi's name()/version() ABORT if the loader ever
    // calls them: the bug this pins (the client loader ran both before the
    // tag check, which the server loader had already fixed) is exactly
    // "plugin code executed against an incompatible ABI". A clean
    // AbiMismatch record here therefore proves the gate order; running the
    // old order dies in the fixture instead.
    const auto fixtures = LoadedFixtures::Load({Candidate("fixture-client-bad-abi.so")});

    REQUIRE(fixtures->records.size() == 1);
    const auto& record = fixtures->records.front();
    CHECK(record.status == LoadStatus::AbiMismatch);
    CHECK(record.abi_tag == "definitely-not-this-toolchain");
    CHECK(record.name.empty());  // never read
}

TEST_CASE("a client plugin whose identity throws fails alone; the next one loads",
          "[client_plugins][loader]") {
    // The identity symbols were called bare: the throw unwound LoadAll and
    // every later plugin (the bundled ones included) never loaded.
    const auto fixtures = LoadedFixtures::Load(
        {Candidate("fixture-client-throwing-name.so"), Candidate("fixture-client.so")});
    REQUIRE(fixtures->records.size() == 2);
    CHECK(fixtures->records[0].status == LoadStatus::RegistrationThrew);
    CHECK(fixtures->records[0].error.find("minimal_client_plugin_name threw") !=
          std::string::npos);
    CHECK(fixtures->records[1].status == LoadStatus::Loaded);
}

TEST_CASE("a client plugin's settings file is named for its declared name, not its module",
          "[client_plugins][loader]") {
    // Bundled modules are minimal_<x>.so for plugin <x>: the file was read
    // as client-plugins.d/minimal_<x>.json while every doc says <x>.json.
    TempDir dir;
    const auto bundled = dir.path() / "bundled" / "fixture";
    std::filesystem::create_directories(bundled);
    std::filesystem::copy_file(FixturePath("fixture-client.so"),
                               bundled / "minimal_fixture_client.so");
    const auto config_dir = dir.path() / "client-plugins.d";
    std::filesystem::create_directories(config_dir);
    std::ofstream(config_dir / "fixture-client.json") << R"({"echo_value": "by-name"})";
    std::ofstream(config_dir / "minimal_fixture_client.json") << R"({"echo_value": "by-stem"})";

    ClientPluginConfig config;
    const auto candidates = DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user",
                                                  config, config_dir);
    REQUIRE(candidates.size() == 1);
    const auto fixtures = LoadedFixtures::Load(candidates);
    REQUIRE(fixtures->records.front().ok());
    REQUIRE(fixtures->registries.status_segments.All().size() == 1);
    CHECK(fixtures->registries.status_segments.All().front()->Render({}).text == "by-name");

    // A name that is no file name never reaches outside the directory.
    PluginCandidate escaping;
    minimal::common::ReadPluginConfigFile(config_dir, "client-plugins.d", "../escape", escaping);
    REQUIRE(escaping.config_error.has_value());
    CHECK(escaping.config_error->find("cannot name a settings file") != std::string::npos);

    // A broken file under the declared name refuses the plugin, naming it.
    std::ofstream(config_dir / "fixture-client.json") << "[1]";
    const auto refused = LoadedFixtures::Load(candidates);
    CHECK(refused->records.front().status == LoadStatus::ConfigRefused);
    CHECK(refused->records.front().error.find("client-plugins.d/fixture-client.json") !=
          std::string::npos);
}

TEST_CASE("the client loader loads a real plugin through a real dlopen",
          "[client_plugins][loader]") {
    const auto fixtures =
        LoadedFixtures::Load({Candidate("fixture-client.so", {{"echo_value", "hello"}})});
    REQUIRE(fixtures->records.size() == 1);
    const auto& record = fixtures->records.front();
    REQUIRE(record.ok());
    CHECK(record.name == "fixture-client");
    CHECK(record.abi_tag == std::string(minimal::common::AbiTag()));

    // Every additive slot the fixture registered is visible, attributed.
    REQUIRE(fixtures->registries.status_segments.All().size() == 1);
    // Config echo: the segment renders THIS plugin's own config slice, through
    // a real dlopen.
    CHECK(fixtures->registries.status_segments.All().front()->Render({}).text == "hello");
    CHECK(fixtures->registries.status_segments.Find("fixture_seg") != nullptr);

    REQUIRE(fixtures->registries.tool_renderers.Find("fixture_tool") != nullptr);
    REQUIRE(fixtures->registries.display_renderers.Find("fixture_kind") != nullptr);

    // A client-side /-command, attributed and runnable.
    REQUIRE(fixtures->registries.client_commands.All().size() == 1);
    CHECK(fixtures->registries.client_commands.All().front()->name() == "fixture-cmd");
    CHECK(record.registered.at("client_commands") == std::vector<std::string>{"fixture-cmd"});
    fixtures->registries.client_commands.All().front()->Run({"a"}, "a b");
    CHECK(record.registered.at("display_renderers") == std::vector<std::string>{"fixture_kind"});

    bool has_minilang = false;
    for (const auto& grammar : fixtures->registries.grammars.All()) {
        if (grammar->Language() == "minilang") has_minilang = true;
    }
    CHECK(has_minilang);

    REQUIRE(fixtures->registries.views.Find("fixture.panel") != nullptr);
    REQUIRE(fixtures->registries.views.Find("fixture.modal") != nullptr);
    // The views are live components (panel render is assertable text).
    CHECK(ToText(fixtures->registries.views.Find("fixture.panel")->component()->Render()) ==
          "fixture panel");

    // The start view landed through a real dlopen too, and the per-render
    // session context reaches it (empty string = the app-level empty state).
    REQUIRE(fixtures->records.front().registered.at("start_views").size() == 1);
    REQUIRE(fixtures->registries.start_views.Find("fixture.start") != nullptr);
    CHECK(ToText(fixtures->registries.start_views.Find("fixture.start")->Render("", Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor))) ==
          "fixture start:");
    CHECK(ToText(fixtures->registries.start_views.Find("fixture.start")->Render("sess-1",
                                                                    Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor))) ==
          "fixture start:sess-1");

    // Message-kind claim recorded (first-claimant semantics tested above).
    bool claimed_thinking = false;
    for (const auto& attribution : fixtures->registries.message_renderers.attributions()) {
        if (attribution.original_name == ToString(ChatRowKind::Thinking) &&
            attribution.plugin_name == "fixture-client") {
            claimed_thinking = true;
        }
    }
    CHECK(claimed_thinking);

    // The exclusive slots were NOT touched by this fixture.
    CHECK_FALSE(fixtures->registries.chat_surface.held());
    CHECK_FALSE(fixtures->registries.markdown_engine.held());
}

TEST_CASE("a second plugin with a loaded plugin's name is refused before any hook runs",
          "[client_plugins][loader]") {
    // The same .so loaded twice = the same plugin NAME twice. Attribution and
    // rollback are keyed by name, so the second copy is refused outright; the
    // first keeps its exclusive slots. (Two DIFFERENT plugins claiming one
    // exclusive slot is the registry-level test above.)
    const auto fixtures = LoadedFixtures::Load(
        {Candidate("fixture-client-exclusive.so"), Candidate("fixture-client-exclusive.so")});

    REQUIRE(fixtures->records.size() == 2);
    CHECK(fixtures->records[0].ok());
    CHECK(fixtures->records[1].status == LoadStatus::DuplicateName);
    CHECK(fixtures->registries.chat_surface.held());
    CHECK(fixtures->registries.chat_surface.holder() == "fixture-client-exclusive");
    CHECK(fixtures->registries.markdown_engine.held());
    CHECK(fixtures->registries.markdown_engine.holder() == "fixture-client-exclusive");
    REQUIRE(fixtures->registries.chat_surface.get() != nullptr);
}

TEST_CASE("a partial registration is rolled back, and a later plugin reusing "
          "the same view id loads clean",
          "[client_plugins][loader]") {
    // fixture-client-partial-throw: register_views succeeds (claims
    // "fixture.panel"), register_renderers throws. Without rollback, the
    // view would stay live and the SECOND candidate below (fixture-client,
    // which also claims "fixture.panel") would collide against a plugin that
    // never actually loaded.
    const auto fixtures = LoadedFixtures::Load(
        {Candidate("fixture-client-partial-throw.so"), Candidate("fixture-client.so")});

    REQUIRE(fixtures->records.size() == 2);
    CHECK_FALSE(fixtures->records[0].ok());
    CHECK(fixtures->records[0].name == "fixture-client-partial-throw");
    CHECK(fixtures->records[1].ok());
    CHECK(fixtures->records[1].name == "fixture-client");

    // Exactly ONE "fixture.panel" attribution survives, and it belongs to
    // the plugin that actually loaded -- the failed plugin's own claim was
    // stripped, not left to collide.
    int panel_attributions = 0;
    std::string owner;
    for (const auto& attribution : fixtures->registries.views.attributions()) {
        if (attribution.original_name == "fixture.panel") {
            ++panel_attributions;
            owner = attribution.plugin_name;
        }
    }
    CHECK(panel_attributions == 1);
    CHECK(owner == "fixture-client");

    // Find() resolves to the healthy plugin's component, not a dangling
    // pointer into whatever the failed plugin registered.
    REQUIRE(fixtures->registries.views.Find("fixture.panel") != nullptr);
    CHECK(ToText(fixtures->registries.views.Find("fixture.panel")->component()->Render()) ==
          "fixture panel");
}

TEST_CASE("the md4c engine carries the streaming contract", "[client_plugins]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    MarkdownEngineRegistry engines;
    minimal::client::markdown_md4c::RegisterEngine(engines, nullptr, nullptr);
    REQUIRE(engines.get() != nullptr);
    CHECK(engines.held());

    // Complete-text render.
    const auto rendered = ToText(engines.get()->Render("hello **world**", theme));
    CHECK(rendered.find("hello") != std::string::npos);
    CHECK(rendered.find("world") != std::string::npos);

    // Streaming: deltas append, Finalize reparses authoritatively. Partial
    // input may be rendered unsoundly by an engine that reparses early -- the
    // contract only fixes the FINALIZED output.
    auto stream = engines.get()->MakeStream();
    stream->AppendDelta("part one, ");
    stream->AppendDelta("part two");
    stream->Finalize();
    const auto finalized = ToText(stream->Render(theme));
    CHECK(finalized.find("part one,") != std::string::npos);
    CHECK(finalized.find("part two") != std::string::npos);
}

TEST_CASE("the md4c engine mutes a whole image annotation, not its last word",
          "[client_plugins]") {
    // Text is pushed one run per word, and the annotation's mute reached
    // only the last run: "[image: " kept the body colour.
    Theme theme = Theme::Parse(R"({"name":"t","colors":{"muted":"#ff0000"}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(60), ftxui::Dimension::Fixed(3));
    ftxui::Render(screen, renderer.Render("see ![alt](pic.png) here\n"));
    std::string row;
    for (int x = 0; x < screen.dimx(); ++x) row += screen.PixelAt(x, 0).character;
    const auto at = row.find("[image:");
    REQUIRE(at != std::string::npos);
    const ftxui::Color muted = theme.ColorFor("muted");
    for (std::size_t x = at; x < at + std::string("[image: pic.png]").size(); ++x) {
        INFO("column " << x);
        CHECK(screen.PixelAt(static_cast<int>(x), 0).foreground_color == muted);
    }
}

TEST_CASE("the md4c engine renders GFM table HEADER cells", "[client_plugins]") {
    // md4c emits the distinct MD_BLOCK_TH enum for a header cell, which the
    // renderer's cell handling used to key on MD_BLOCK_TD alone -- header
    // cells fell to the empty-text default and every GFM table lost its
    // header row.
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    const auto rendered =
        ToText(renderer.Render("| Head | Tail |\n| --- | --- |\n| 1 | 2 |\n"));
    CHECK(rendered.find("Head") != std::string::npos);
    CHECK(rendered.find("Tail") != std::string::npos);
    CHECK(rendered.find("1") != std::string::npos);   // body cells still render
}

TEST_CASE("the md4c engine never wraps a word's punctuation away from an inline span",
          "[client_plugins]") {
    // md4c reports `yy` and the "," after it as separate texts; as separate
    // flexbox runs the "," could wrap onto a line of its own.
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    for (const std::string source : {"xxxxxxxxx `yy`, zz", "xxxxxxxxx **yy**. zz"}) {
        ftxui::Screen screen(12, 4);
        ftxui::Render(screen, renderer.Render(source));
        // Cell by cell: ToString's style escapes would split "yy" from ".".
        std::string frame;
        for (int y = 0; y < screen.dimy(); ++y) {
            frame += '\n';
            for (int x = 0; x < screen.dimx(); ++x) frame += screen.PixelAt(x, y).character;
        }
        INFO(frame);
        CHECK(frame.find("\n,") == std::string::npos);
        CHECK(frame.find("\n.") == std::string::npos);
        CHECK((frame.find("yy,") != std::string::npos || frame.find("yy.") != std::string::npos));
    }
}

namespace {

// The rendered rows, cell by cell (ToString's style escapes would split
// runs), trailing blanks trimmed. A cell nothing drew reads as a space (no
// wide glyphs in these cases, whose second cells are empty too).
std::vector<std::string> RenderedRows(const ftxui::Element& element, int width, int height) {
    ftxui::Screen screen(width, height);
    ftxui::Render(screen, element);
    std::vector<std::string> rows;
    for (int y = 0; y < screen.dimy(); ++y) {
        std::string row;
        for (int x = 0; x < screen.dimx(); ++x) {
            const std::string& cell = screen.PixelAt(x, y).character;
            row += cell.empty() ? " " : cell;
        }
        while (!row.empty() && row.back() == ' ') row.pop_back();
        rows.push_back(row);
    }
    return rows;
}

std::string Joined(const std::vector<std::string>& rows) {
    std::string out;
    for (const std::string& row : rows) out += row + "\n";
    return out;
}

}  // namespace

TEST_CASE("the md4c engine folds a long code line under a marker instead of clipping it",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    const std::string line = "call(first_argument, second_argument, LAST_ARG);";
    const auto rows = RenderedRows(renderer.Render("```\n" + line + "\n```\n"), 24, 8);
    INFO(Joined(rows));
    // Every character survives, in order: the first row under the block's
    // rule, the rest each under the rule and a continuation marker.
    const std::string rule = "\u258F ";
    const std::string folded = rule + "\u21AA ";
    REQUIRE(rows.size() > 2);
    REQUIRE(rows[0].rfind(rule, 0) == 0);
    std::string drawn = rows[0].substr(rule.size());
    for (std::size_t i = 1; i < rows.size() && !rows[i].empty(); ++i) {
        REQUIRE(rows[i].rfind(folded, 0) == 0);
        drawn += rows[i].substr(folded.size());
    }
    CHECK(drawn == line);
}

TEST_CASE("the md4c engine marks a fence with no language apart from prose",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    const auto rows = RenderedRows(renderer.Render("prose\n\n```pyhton\ncode  here\n```\n"),
                                   40, 6);
    INFO(Joined(rows));
    REQUIRE(rows.size() > 2);
    CHECK(rows[0] == "prose");
    CHECK(rows[2] == "\u258F code  here");
}

TEST_CASE("the md4c engine breaks a word wider than the line instead of clipping it",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    const auto rows = RenderedRows(
        renderer.Render("see https://example.com/a/very/long/path/to/the-END here"), 20, 6);
    INFO(Joined(rows));
    std::string drawn;
    for (const std::string& row : rows) drawn += row;
    CHECK(drawn.find("the-END") != std::string::npos);
    CHECK(drawn.find("here") != std::string::npos);
}

TEST_CASE("the md4c engine reflows a soft line break; a typed message keeps its lines",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    CHECK(RenderedRows(renderer.Render("one two\nthree"), 40, 3)[0] == "one two three");
    // A hard break (two trailing spaces) still breaks.
    CHECK(RenderedRows(renderer.Render("one two  \nthree"), 40, 3)[0] == "one two");
    minimal::client::plugins::MarkdownOptions typed;
    typed.keep_indent = true;
    CHECK(RenderedRows(renderer.Render("one two\nthree", typed), 40, 3)[0] == "one two");
}

TEST_CASE("the md4c engine stacks a table's rows when the grid does not fit",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    const std::string table =
        "| Name | Description |\n| --- | --- |\n"
        "| alpha | the first entry of a fairly wide table |\n"
        "| beta | RIGHTMOST |\n";
    // Wide enough: one grid row per table row.
    const auto wide = RenderedRows(renderer.Render(table), 80, 6);
    INFO(Joined(wide));
    CHECK(wide[0].find("Name") != std::string::npos);
    CHECK(wide[0].find("Description") != std::string::npos);
    // Too narrow for the grid: every cell still shows, under its header.
    const auto narrow = RenderedRows(renderer.Render(table), 30, 12);
    INFO(Joined(narrow));
    const std::string drawn = Joined(narrow);
    CHECK(drawn.find("RIGHTMOST") != std::string::npos);
    CHECK(drawn.find("Description") != std::string::npos);
    CHECK(narrow[0].rfind("Name", 0) == 0);
    CHECK(narrow[0].find("alpha") != std::string::npos);
}

TEST_CASE("the md4c engine stacks a long table label on its own line",
          "[client_plugins][markdown]") {
    // A label over the cap sized the shared label column: values were
    // squeezed into a strip, clipped, or gone where the label filled the
    // terminal. It now takes its own line, its value indented below, and the
    // short labels keep a tight column.
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    struct Sample {
        std::string markdown;
        std::string first_row;              // a short label in its tight column
        std::string long_label;             // drawn whole, on lines of its own
        std::vector<std::string> long_values;  // each on its own line, indented
        std::vector<std::string> values;    // every other value
    };
    const std::vector<Sample> samples = {
        {"| Model | Turns | Input tokens | Output tokens | Cached input tokens (read from the "
         "provider's prompt cache) | Cost (USD) |\n"
         "| --- | ---: | ---: | ---: | ---: | ---: |\n"
         "| anthropic/claude-sonnet-5-5 | 14 | 182,340 | 12,904 | 1,204,118 | $1.42 |\n"
         "| openai/gpt-5.2-mini | 3 | 40,112 | 3,870 | 0 | $0.09 |\n",
         "Model          anthropic/claude-sonnet-5-5",
         "Cached input tokens (read from the provider's prompt cache)",
         {"1,204,118", "0"},
         {"14", "182,340", "12,904", "$1.42", "openai/gpt-5.2-mini", "40,112", "3,870",
          "$0.09"}},
        {"| Tool | Rule | Decision | Where the rule comes from (preset entry, plugin default or "
         "a grant made in this session) |\n"
         "| --- | --- | --- | --- |\n"
         "| bash | `git diff *` | allow | the helper preset's entry |\n"
         "| fs_write | `src/**` | ask | the tools-fs default, since no preset entry names it |\n",
         "Tool      bash",
         "Where the rule comes from (preset entry, plugin default or a grant made in this "
         "session)",
         {"the helper preset's entry", "the tools-fs default, since no preset entry names it"},
         {"git diff *", "allow", "fs_write", "src/**", "ask"}},
    };
    for (const Sample& sample : samples) {
        for (const int width : {60, 80, 100}) {
            const auto rows = RenderedRows(renderer.Render(sample.markdown), width, 24);
            INFO("width " << width << "\n" << Joined(rows));
            REQUIRE_FALSE(rows.empty());
            CHECK(rows[0] == sample.first_row);
            const std::string drawn = Joined(rows);
            for (const std::string& value : sample.values) {
                CHECK(drawn.find(value) != std::string::npos);
            }
            // Each long value sits on its own indented line, right after the
            // label's lines, which hold the whole label and nothing else.
            const std::string label_start = sample.long_label.substr(0, 20);
            for (const std::string& value : sample.long_values) {
                std::string indented = "  ";
                indented += value;
                const auto at = std::find(rows.begin(), rows.end(), indented);
                REQUIRE(at != rows.end());
                auto label = at;
                while (label != rows.begin() && label->rfind(label_start, 0) != 0) --label;
                std::string label_text;
                for (auto line = label; line != at; ++line) {
                    if (!label_text.empty()) label_text += ' ';
                    label_text += *line;
                }
                CHECK(label_text == sample.long_label);
            }
        }
    }
}

TEST_CASE("the md4c engine decodes the typography entities models write",
          "[client_plugins][markdown]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    minimal::client::markdown_md4c::MarkdownRenderer renderer(&theme, nullptr);
    CHECK(RenderedRows(renderer.Render("a &mdash; b&hellip;"), 40, 2)[0] ==
          "a \u2014 b\u2026");
}

TEST_CASE("client plugin discovery: provenance defaults, merge, and round-trip",
          "[client_plugins][discovery]") {
    // Round-trip: unmodelled keys survive the rewrite.
    const std::string original = R"({
        "plugins": [{"file": "todo.so", "provenance": "bundled", "enabled": true}],
        "aliases": {"myplugin.widget": "widget"},
        "future_key": {"anything": true}
    })";
    auto parsed = ParseClientPluginConfig(original);
    REQUIRE(parsed.plugins.size() == 1);
    const auto rewritten = SerializeClientPluginConfig(parsed);
    auto reparsed = ParseClientPluginConfig(rewritten);
    REQUIRE(reparsed.plugins.size() == 1);
    CHECK(reparsed.plugins[0].enabled == true);
    CHECK(reparsed.aliases.count("myplugin.widget") == 1);

    // An inline config is refused, naming the client's own per-plugin file.
    const auto inline_config = ParseClientPluginConfig(
        R"({"plugins": [{"file": "todo.so", "config": {"tick_ms": 500}}]})");
    REQUIRE(inline_config.problems.size() == 1);
    // By the plugin's name, which the list file does not know -- never the
    // module's stem.
    CHECK(inline_config.problems[0].find("client-plugins.d/<the plugin's name>.json") !=
          std::string::npos);
    CHECK(reparsed.preserved.contains("future_key"));

    // Discovery merges new entries in file order: bundled first (default
    // ENABLED), then user (default DISABLED).
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "bundled/one");
    std::filesystem::create_directories(dir.path() / "user");
    std::ofstream(dir.path() / "bundled/one/a.so") << "stub";
    std::ofstream(dir.path() / "bundled/one/b.so") << "stub";
    std::ofstream(dir.path() / "user/c.so") << "stub";

    ClientPluginConfig config;
    const auto candidates =
        DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user", config);
    REQUIRE(candidates.size() == 3);
    CHECK(candidates[0].file.filename() == "a.so");
    CHECK(candidates[0].provenance == Provenance::Bundled);
    CHECK(candidates[0].enabled);   // bundled default
    CHECK(candidates[2].file.filename() == "c.so");
    CHECK_FALSE(candidates[2].enabled);   // user default
    REQUIRE(config.plugins.size() == 3);  // written back for persistence
}

TEST_CASE("client plugin config: a wrong-typed entry is a named problem, never a default",
          "[client_plugins][discovery]") {
    // A typo'd entry used to degrade to "disabled" / "user" silently. Now each
    // bad entry is dropped AND named, the host warns, and the file is never
    // rewritten over the user's bytes.
    const std::string text = R"({
        "plugins": [
            {"file": "a.so", "enabled": "false"},
            {"file": "c.so", "provenance": 5, "enabled": true},
            {"file": "d.so", "enable": true},
            {"file": "ok.so", "enabled": true}
        ]
    })";

    ClientPluginConfig parsed;
    REQUIRE_NOTHROW(parsed = ParseClientPluginConfig(text));
    REQUIRE(parsed.plugins.size() == 1);
    CHECK(parsed.plugins[0].file == "ok.so");
    CHECK(parsed.plugins[0].enabled == true);
    CHECK_FALSE(parsed.plugins[0].provenance.has_value());   // resolved at discovery

    REQUIRE(parsed.problems.size() == 3);
    CHECK(parsed.problems[0].find("plugins[0].enabled: must be true or false") != std::string::npos);
    CHECK(parsed.problems[1].find("plugins[1].provenance: must be a string") != std::string::npos);
    CHECK(parsed.problems[2].find("plugins[2].enable: unknown field") != std::string::npos);
}

TEST_CASE("client plugin discovery: a bundled plugin whose entry is broken never comes back on",
          "[client_plugins][discovery]") {
    // The entry is dropped as a problem; discovery used to add a fresh
    // default entry for the file -- bundled, so ENABLED -- and a plugin the
    // user had turned off loaded for that run.
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "bundled/one");
    std::ofstream(dir.path() / "bundled/one/off.so") << "stub";
    std::ofstream(dir.path() / "bundled/one/typo.so") << "stub";
    std::ofstream(dir.path() / "bundled/one/garbled.so") << "stub";
    ClientPluginConfig config = ParseClientPluginConfig(R"({"plugins": [
        {"file": "off.so", "enabled": false, "provenanse": "bundled"},
        {"file": "typo.so", "enabled": true, "enable": 1},
        {"file": "garbled.so", "enabled": "no"}
    ]})");
    REQUIRE(config.problems.size() == 3);
    const auto candidates =
        DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user", config);
    REQUIRE(candidates.size() == 3);
    for (const auto& candidate : candidates) {
        INFO(candidate.file.filename().string());
        const bool expect = candidate.file.filename() == "typo.so";   // it said true
        CHECK(candidate.enabled == expect);
    }
}

TEST_CASE("client plugin discovery: a user-dir twin of a bundled basename is its own "
          "disabled entry",
          "[client_plugins][discovery]") {
    // Entries are keyed by (file, provenance), not basename alone: a user-dir
    // .so named like a bundled one used to match the bundled entry and
    // inherit its enabled:true -- loading a plugin nobody opted into.
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "bundled/one");
    std::filesystem::create_directories(dir.path() / "user");
    std::ofstream(dir.path() / "bundled/one/twin.so") << "stub";
    std::ofstream(dir.path() / "user/twin.so") << "stub";

    ClientPluginConfig config;
    const auto candidates =
        DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user", config);
    REQUIRE(candidates.size() == 2);   // two entries, not one shared one
    CHECK(candidates[0].provenance == Provenance::Bundled);
    CHECK(candidates[0].enabled);        // bundled default, its own entry
    CHECK(candidates[1].provenance == Provenance::User);
    CHECK_FALSE(candidates[1].enabled);  // user default -- nothing inherited
    REQUIRE(config.plugins.size() == 2);
    CHECK(config.plugins[0].file == "twin.so");
    CHECK(config.plugins[0].provenance == Provenance::Bundled);
    CHECK(config.plugins[1].file == "twin.so");
    CHECK(config.plugins[1].provenance == Provenance::User);
}

TEST_CASE("client plugin discovery: a stale persisted entry warns nothing once its "
          "file is gone",
          "[client_plugins][discovery][invariant]") {
    // The persisted client-plugins.json is never pruned. The both-provenances
    // collision warning must scan the DISCOVERED files (the server's rule --
    // the client had reintroduced the scan over the persisted list), or a
    // stale user entry for a deleted .so warns forever about a twin that no
    // longer exists.
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "bundled/one");
    std::filesystem::create_directories(dir.path() / "user");
    std::ofstream(dir.path() / "bundled/one/a.so") << "stub";
    // twin.so existed once, was disabled, then deleted: the entry survives.

    ClientPluginConfig config;
    config.plugins.push_back({"a.so", Provenance::Bundled, true});
    config.plugins.push_back({"twin.so", Provenance::User, false});

    bool warned = false;
    {
        minimal::testing::LogCapture capture;
        DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user", config);
        warned = capture.Count("collide") > 0;
    }
    CHECK_FALSE(warned);

    // The real case still warns: twin.so present on BOTH sides of the disk.
    std::ofstream(dir.path() / "bundled/one/twin.so") << "stub";
    std::ofstream(dir.path() / "user/twin.so") << "stub";
    bool twin_warned = false;
    {
        minimal::testing::LogCapture capture;
        DiscoverClientPlugins(dir.path() / "bundled", dir.path() / "user", config);
        twin_warned = capture.Count("collide") > 0;
    }
    CHECK(twin_warned);
}

TEST_CASE("theme sections merge after core roles and never shadow them",
          "[client_plugins][invariant]") {
    // Section roles are addressable as section.role; a section role colliding
    // with a core role is IGNORED -- core wins, whatever the theme file says.
    const std::string doc = R"({
        "name": "test",
        "colors": {"user_message": "#ff0000"},
        "sections": {"todo_plugin": {"card": "#00ff00", "user_message": "#0000ff"}}
    })";
    const Theme theme = Theme::Parse(doc, ColorDepth::Truecolor);
    CHECK(theme.ColorFor("todo_plugin.card") == ftxui::Color(0, 255, 0));
    // Core wins on the collision attempt:
    CHECK(theme.ColorFor("user_message") == ftxui::Color(255, 0, 0));
}

TEST_CASE("ui.json: missing and malformed files degrade to defaults", "[client_plugins]") {
    TempDir dir;
    auto ui = LoadUiConfig(dir.path());
    CHECK(ui.status_segments.empty());

    std::ofstream(dir.path() / "ui.json") << "{ not json";
    ui = LoadUiConfig(dir.path());
    CHECK(ui.status_segments.empty());

    std::ofstream(dir.path() / "ui.json") << R"({"status_segments": {"a": false}, "future": 1})";
    ui = LoadUiConfig(dir.path());
    REQUIRE(ui.status_segments.count("a") == 1);
    CHECK(ui.status_segments.at("a").hidden);
}

TEST_CASE("keybindings EnsureDefault never overwrites an existing binding",
          "[client_plugins]") {
    auto keys = Keybindings::Parse(R"({"fixture.panel": "ctrl+g"})");
    CHECK_FALSE(keys.EnsureDefault("fixture.panel", "ctrl+p"));
    CHECK(keys.KeyFor("fixture.panel") == "ctrl+g");
    CHECK(keys.EnsureDefault("fixture.other", "ctrl+u"));
    CHECK(keys.KeyFor("fixture.other") == "ctrl+u");
}

TEST_CASE("command notices carry the display mode and are type-disjoint from chat rows",
          "[client_plugins][invariant]") {
    // The §4.4 invariant, client half: a CommandResult becomes a CommandNotice
    // -- display fields intact -- and CommandNotice has no path into the chat
    // row model. A View result with a view_hint survives the trip; the TUI
    // opens the view instead of rendering a line.
    v1::CommandResult result;
    result.set_request_id("cmd-1");
    result.set_status(v1::COMMAND_STATUS_OK);
    result.set_display(v1::COMMAND_DISPLAY_VIEW);
    result.set_view_hint("sessions");
    const auto notice = NoticeFromCommandResult(result);
    CHECK(notice.display == v1::COMMAND_DISPLAY_VIEW);
    CHECK(notice.view_hint == "sessions");
    CHECK_FALSE(notice.is_error);

    // An error result rides the STATUS display (dispatcher downgrade).
    v1::CommandResult failed;
    failed.set_status(v1::COMMAND_STATUS_ERROR);
    // The STATUS downgrade of an error result happens server-side (the
    // dispatcher), so the client-side contract is: display survives the trip
    // as set -- UNSPECIFIED is not rewritten here.
    failed.set_display(v1::COMMAND_DISPLAY_STATUS);
    const auto error_notice = NoticeFromCommandResult(failed);
    CHECK(error_notice.is_error);
    CHECK(error_notice.display == v1::COMMAND_DISPLAY_STATUS);
}

// Track R1b-1's load-bearing test: the host's seam objects (AttentionSink,
// ClientApi) were bound INLINE into the loader constructor -- unique_ptr
// temporaries destroyed at the end of that full expression, while every
// plugin's registration context kept the raw pointers for post-load use.
// The fixture's status segment raises tab attention from Render(), which is
// post-load seam use exactly like a real plugin's; with the temporaries
// restored this test is an ASan finding and the raise never lands.
TEST_CASE("host seams survive the load: a plugin raises attention AFTER LoadAll",
          "[client_plugins][seams]") {
    const auto fixtures = LoadedFixtures::Load({Candidate(
        "fixture-client.so", {{"echo_value", "seam-check"}, {"raise_tab", "seam-session"}})});
    REQUIRE(fixtures->records.size() == 1);
    REQUIRE(fixtures->records[0].ok());

    const auto* segment = fixtures->registries.status_segments.Find("fixture_seg");
    REQUIRE(segment != nullptr);

    // Post-load use: the load is long over; the sink must still be alive.
    CHECK(segment->Render({}).text == "seam-check");
    CHECK(fixtures->attention.TabRaised("seam-session"));
}

#ifndef MINIMAL_LOGO_PLUGIN
#error "MINIMAL_LOGO_PLUGIN must name the built logo plugin"
#endif

// The FIRST bundled client plugin, loaded as a real artifact: proves the
// start-view seam end to end through dlopen, and pins the contract the TUI
// relies on (a start view renders for BOTH the app-level empty state and a
// session, and -- with block styles and regenerate_per_session being the
// default -- two sessions do not share one banner). The terminal width here
// is whatever the test runs in; logo_view_test drives chosen widths.
TEST_CASE("the bundled logo plugin loads through the real loader and renders art",
          "[client_plugins][logo]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_LOGO_PLUGIN, Provenance::Bundled, /*enabled=*/true,
        {{"styles", {"blocks", "runes", "digits", "hex", "noise"}}}}});
    REQUIRE(fixtures->records.size() == 1);
    const auto& record = fixtures->records.front();
    REQUIRE(record.ok());
    CHECK(record.name == "logo");
    REQUIRE(record.registered.at("start_views").size() == 1);

    const auto* view = fixtures->registries.start_views.Find("logo.banner");
    REQUIRE(view != nullptr);
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);

    const auto app_art = ToText(view->Render("", theme));
    CHECK(!app_art.empty());
    // The per-session seed: each new session keys its own generation. Two
    // sessions CAN draw the same banner -- a marked style fills every glyph
    // with one marker from a small pool, so a pair collides about once per
    // (styles x markers) -- so the check is that eight sessions are not all
    // alike, not that any two differ.
    std::set<std::string> banners;
    for (int i = 0; i < 8; ++i) {
        const auto art = ToText(view->Render("session-" + std::to_string(i), theme));
        CHECK(!art.empty());
        banners.insert(art);
    }
    CHECK(banners.size() > 1);
}

// A text with no glyph in the built-in set still gets its start view: the
// view draws it as plain text (its own fallback), where the plugin used to
// skip registering the view altogether.
TEST_CASE("the bundled logo plugin shows a text it has no glyphs for as plain text",
          "[client_plugins][logo][regression]") {
    PluginCandidate candidate;
    candidate.file = MINIMAL_LOGO_PLUGIN;
    candidate.provenance = Provenance::Bundled;
    candidate.enabled = true;
    candidate.config = {{"text", "minimalQ"}};
    const auto fixtures = LoadedFixtures::Load({candidate});
    REQUIRE(fixtures->records.size() == 1);
    const auto& record = fixtures->records.front();
    REQUIRE(record.ok());
    REQUIRE(record.registered.at("start_views").size() == 1);
    const auto* view = fixtures->registries.start_views.Find("logo.banner");
    REQUIRE(view != nullptr);
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    CHECK(ToText(view->Render("", theme)).find("minimalQ") != std::string::npos);
}

#ifndef MINIMAL_CONFIG_VIEW_PLUGIN
#error "MINIMAL_CONFIG_VIEW_PLUGIN must name the built config-view plugin"
#endif

// config-view as the real artifact, through the real loader: the "config"
// modal and the /config command both register. Its sources are also compiled
// into the test binary (schema_form_test), which proves the logic but not
// that the bundled module registers anything.
TEST_CASE("the bundled config-view plugin registers its view and /config",
          "[client_plugins][config_view]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_CONFIG_VIEW_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    const auto& record = fixtures->records.front();
    INFO(record.error);
    REQUIRE(record.ok());
    CHECK(record.name == "config-view");
    CHECK(fixtures->registries.views.Find("config") != nullptr);
    bool found = false;
    for (const auto& command : fixtures->registries.client_commands.All()) {
        found = found || command->name() == "config";
    }
    CHECK(found);
}

#ifndef MINIMAL_HELP_VIEW_PLUGIN
#error "MINIMAL_HELP_VIEW_PLUGIN must name the built help-view plugin"
#endif

// help-view as the real artifact: both overlays and both commands register,
// the keymap under core's old action id with its default key.
TEST_CASE("the bundled help-view plugin registers its overlays, /keymap and /help",
          "[client_plugins][help_view]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_HELP_VIEW_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    const View* keymap = fixtures->registries.views.Find("help.overlay");
    REQUIRE(keymap != nullptr);
    CHECK(keymap->spec().default_keybinding == "alt+h");
    CHECK(fixtures->registries.views.Find("help.commands") != nullptr);
    std::vector<std::string> commands;
    for (const auto& command : fixtures->registries.client_commands.All()) {
        commands.emplace_back(command->name());
    }
    std::sort(commands.begin(), commands.end());
    CHECK(commands == std::vector<std::string>{"help", "keymap"});
}

#ifndef MINIMAL_THEME_VIEW_PLUGIN
#error "MINIMAL_THEME_VIEW_PLUGIN must name the built theme-view plugin"
#endif

TEST_CASE("the bundled theme-view plugin registers its picker and a beside-turn /theme",
          "[client_plugins][theme_view]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_THEME_VIEW_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    CHECK(fixtures->registries.views.Find("theme") != nullptr);
    REQUIRE(fixtures->registries.client_commands.Find("theme") != nullptr);
    CHECK(fixtures->registries.client_commands.Find("theme")->runs_beside_turn());
}

#ifndef MINIMAL_SELECTION_VIEW_PLUGIN
#error "MINIMAL_SELECTION_VIEW_PLUGIN must name the built selection-view plugin"
#endif

// The view ids are the server's view_hint names: a hint opens them with no
// core mapping.
TEST_CASE("the bundled selection-view plugin registers the agents, models and subagent-models views",
          "[client_plugins][selection_view]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_SELECTION_VIEW_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    for (const char* id : {"agents", "models", "subagent-models"}) {
        INFO(id);
        CHECK(fixtures->registries.views.Find(id) != nullptr);
    }
}

#ifndef MINIMAL_SESSION_VIEW_PLUGIN
#error "MINIMAL_SESSION_VIEW_PLUGIN must name the built session-view plugin"
#endif

TEST_CASE("the bundled session-view plugin registers the sessions and subagents views",
          "[client_plugins][session_view]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_SESSION_VIEW_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    CHECK(fixtures->registries.views.Find("sessions") != nullptr);
    CHECK(fixtures->registries.views.Find("subagents") != nullptr);
}

#ifndef MINIMAL_SESSION_STATUS_PLUGIN
#error "MINIMAL_SESSION_STATUS_PLUGIN must name the built session-status plugin"
#endif

// session-status places its segments itself: composed with nothing
// overriding, the bar is version, session, activity and tokens on the left,
// the session's model, agent, mode and pause state on the right.
TEST_CASE("the bundled session-status plugin places its own segments",
          "[client_plugins][session_status]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_SESSION_STATUS_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    INFO(fixtures->records.front().error);
    REQUIRE(fixtures->records.front().ok());
    const auto bar = minimal::client::ComposeStatusBar(fixtures->registries.status_segments, {});
    std::string shape;
    for (const auto& piece : bar.format) shape += piece.is_segment ? "{" + piece.text + "}" : piece.text;
    // version and session lead, as the old default format had them (the
    // bar's identity; a read-only tab says so in session).
    CHECK(shape ==
          "{version} · {session} · {member} · {watching} · {activity} · {members} · {tokens}{>}"
          "{model_metadata} · {model} · {agent} · {permission_mode} · {retention} · {paused}");
    for (const auto& segment : bar.segments) {
        INFO(segment.id);
        CHECK(segment.placement.has_value());   // every bundled segment places itself
    }
}

TEST_CASE("the highlighter plugins get: plain until the host's is built, then the host's",
          "[client_plugins]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    HostCodeHighlighter proxy;
    CHECK(proxy.CanonicalLanguageFor("py").empty());
    CHECK(proxy.Highlight("a\nb", "python").size() == 2);  // plain, a line per line

    static const auto languages = minimal::client::syntax_grammars::Definitions();
    const SyntaxHighlighter host(theme, languages);
    proxy.Attach(&host);
    CHECK(proxy.CanonicalLanguageFor("py") == "python");
    CHECK(ToText(ftxui::vbox(proxy.Highlight("x = 1", "python"))).find("x = 1") != std::string::npos);
    proxy.Attach(nullptr);   // teardown: plain again, the host's not reached
    CHECK(proxy.CanonicalLanguageFor("py").empty());
}

TEST_CASE("the markdown and action-key seams answer emptily once detached", "[client_plugins]") {
    // ~TuiEnvironment (and TuiApp::Shutdown) detach them before the
    // registries and keymap they forward into go.
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    MarkdownEngineRegistry engines;
    minimal::client::markdown_md4c::RegisterEngine(engines, nullptr, nullptr);
    minimal::client::plugins::HostMarkdownEngine proxy(engines);
    CHECK(ToText(proxy.Render("**b**", theme)).find("**") == std::string::npos);   // the slot's
    proxy.Detach();
    CHECK(ToText(proxy.Render("**b**", theme)).find("**b**") != std::string::npos);   // plain
    CHECK(proxy.MakeStream() != nullptr);

    minimal::client::plugins::HostActionKeys keys;
    keys.Attach([](std::string_view, const ftxui::Event&) { return true; },
                [](std::string_view) { return std::string("ctrl+k"); });
    CHECK(keys.Matches("a", ftxui::Event::Character('k')));
    CHECK(keys.KeyFor("a") == "ctrl+k");
    keys.Attach({}, {});
    CHECK_FALSE(keys.Matches("a", ftxui::Event::Character('k')));
    CHECK(keys.KeyFor("a").empty());
}

TEST_CASE("with no markdown plugin, markdown reads as plain text", "[client_plugins]") {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    MarkdownEngineRegistry engines;
    RegisterPlainMarkdownEngine(engines);
    REQUIRE(engines.get() != nullptr);
    CHECK(engines.holder().empty());  // core's fallback
    CHECK(ToText(engines.get()->Render("hello **world**", theme)) == "hello **world**");
    auto stream = engines.get()->MakeStream();
    stream->AppendDelta("a ");
    stream->AppendDelta("*b*");
    CHECK(ToText(stream->Render(theme)) == "a *b*");

    // A markdown plugin, registered first, keeps the slot.
    MarkdownEngineRegistry claimed;
    claimed.SetAttribution("markdown-md4c");
    minimal::client::markdown_md4c::RegisterEngine(claimed, nullptr, nullptr);
    claimed.ClearAttribution();
    RegisterPlainMarkdownEngine(claimed);
    CHECK(claimed.holder() == "markdown-md4c");
}

// Unconfigured, the banner is the fixed wordmark: every session shows the
// same one -- art or, on a narrow terminal, its `# minimal_` fallback.
TEST_CASE("the bundled logo plugin draws the wordmark by default", "[client_plugins][logo]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_LOGO_PLUGIN, Provenance::Bundled, /*enabled=*/true, {}}});
    REQUIRE(fixtures->records.size() == 1);
    REQUIRE(fixtures->records.front().ok());
    const auto* view = fixtures->registries.start_views.Find("logo.banner");
    REQUIRE(view != nullptr);
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);

    const auto first = ToText(view->Render("session-1", theme));
    // A braille cell (U+2800 block, "\xE2\xA0".."\xE2\xA3") or the fallback.
    const bool braille = first.find("\xE2\xA0") != std::string::npos ||
                         first.find("\xE2\xA1") != std::string::npos ||
                         first.find("\xE2\xA2") != std::string::npos ||
                         first.find("\xE2\xA3") != std::string::npos;
    CHECK((braille || first.find("# minimal_") != std::string::npos));
    CHECK(ToText(view->Render("session-2", theme)) == first);
}

// regenerate_per_session=false must share one banner across every session
// EVEN WHEN the app-level empty state (session id "") is never rendered --
// that used to be the only path that populated the shared cache slot, so a
// caller that jumps straight to a session (e.g. resuming on startup) got a
// fresh banner per session despite the flag.
TEST_CASE("the bundled logo plugin shares one banner when regenerate_per_session is false",
          "[client_plugins][logo]") {
    const auto fixtures = LoadedFixtures::Load({PluginCandidate{
        MINIMAL_LOGO_PLUGIN, Provenance::Bundled, /*enabled=*/true,
        // Block styles: the default wordmark would be shared regardless.
        {{"regenerate_per_session", false},
         {"styles", {"blocks", "runes", "digits", "hex", "noise"}}}}});
    REQUIRE(fixtures->records.size() == 1);
    REQUIRE(fixtures->records.front().ok());

    const auto* view = fixtures->registries.start_views.Find("logo.banner");
    REQUIRE(view != nullptr);
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);

    const auto first = ToText(view->Render("session-1", theme));
    const auto second = ToText(view->Render("session-2", theme));
    CHECK(!first.empty());
    CHECK(first == second);
}

#ifndef MINIMAL_SESSION_EXPORT_PLUGIN
#error "MINIMAL_SESSION_EXPORT_PLUGIN must name the built session-export plugin"
#endif

// The TUI load registers /export and its modal and the shell method; the
// `minimal plugin call` load runs the methods hook alone, with only the data
// path in the context -- the method still registers, nothing else does.
TEST_CASE("session-export registers its shell method; a methods-only load runs nothing else",
          "[client_plugins][plugin_method]") {
    const PluginCandidate candidate{MINIMAL_SESSION_EXPORT_PLUGIN, Provenance::Bundled,
                                    /*enabled=*/true, {}};
    {
        const auto fixtures = LoadedFixtures::Load({candidate});
        REQUIRE(fixtures->records.size() == 1);
        INFO(fixtures->records.front().error);
        REQUIRE(fixtures->records.front().ok());
        CHECK(fixtures->registries.client_commands.Find("export") != nullptr);
        CHECK(FindPluginMethod(fixtures->registries.methods, "session-export", "export") !=
              nullptr);
        CHECK(FindPluginMethod(fixtures->registries.methods, "other", "export") == nullptr);
    }
    const auto api = MakeHostClientApi(nullptr);
    ClientRegistries registries;
    ClientPluginLoader loader(registries, {.client_api = api.get()}, "methods");
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    INFO(records.front().error);
    REQUIRE(records.front().ok());
    CHECK(FindPluginMethod(registries.methods, "session-export", "export") != nullptr);
    CHECK(registries.client_commands.empty());
    CHECK(registries.views.empty());
}


TEST_CASE("a client plugin whose config file could not be read is refused before it is opened",
          "[client_plugins]") {
    // Rejected before dlopen (which runs the module's static initializers),
    // and reported as what happened -- no registration code ran. The file
    // need not even exist: it is never opened.
    PluginCandidate candidate{std::filesystem::path("/nonexistent/never-opened.so"),
                              Provenance::User, /*enabled=*/true, nlohmann::json::object()};
    candidate.config_error = "client-plugins.d/never-opened.json: invalid JSON";
    ClientRegistries registries;
    ClientPluginLoader loader(registries, {});
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    CHECK(records.front().status == LoadStatus::ConfigRefused);
    CHECK(records.front().error.find("never-opened.json") != std::string::npos);
}

TEST_CASE("a loader asked for a hook no registry has refuses, not loads nothing",
          "[client_plugins]") {
    ClientRegistries registries;
    CHECK_THROWS_AS(ClientPluginLoader(registries, {}, "method"), std::invalid_argument);
    CHECK_NOTHROW(ClientPluginLoader(registries, {}, "methods"));
}

TEST_CASE("RebuildingComponent: a build that makes nothing draws nothing, takes no keys",
          "[client_plugins][rebuilding]") {
    // A null build was dereferenced on the next render or event.
    auto stale = std::make_shared<std::atomic<bool>>(true);
    bool null = true;
    int builds = 0;
    const ftxui::Component component =
        ftxui::Make<RebuildingComponent>(stale, [&]() -> ftxui::Component {
            ++builds;
            if (null) return nullptr;
            return ftxui::Renderer([] { return ftxui::text("built"); });
        });
    CHECK_NOTHROW(component->Render());
    CHECK_FALSE(component->OnEvent(ftxui::Event::Character('x')));
    CHECK(builds == 1);   // built (to nothing): not run again until marked
    null = false;
    stale->store(true);
    CHECK(minimal::testing::RenderFrame(component, 20, 1).find("built") != std::string::npos);
    CHECK(builds == 2);
}

TEST_CASE("RebuildingComponent: a build that throws keeps the mark, so the next frame retries",
          "[client_plugins][rebuilding]") {
    auto stale = std::make_shared<std::atomic<bool>>(true);
    int builds = 0;
    bool fail = false;
    const ftxui::Component component = ftxui::Make<RebuildingComponent>(stale, [&]() -> ftxui::Component {
        ++builds;
        if (fail) throw std::runtime_error("build boom");
        return ftxui::Renderer([] { return ftxui::text("built"); });
    });
    component->Render();
    REQUIRE(builds == 1);
    component->Render();
    CHECK(builds == 1);   // not stale: no rebuild

    // Marked; this build throws. The mark used to be cleared first, and the
    // old child detached, so no later frame ever rebuilt.
    // (Through an event: a throw out of ftxui's Render leaves its re-entry
    // latch set, so that path is the caller's containment to own.)
    stale->store(true);
    fail = true;
    CHECK_THROWS(component->OnEvent(ftxui::Event::Custom));
    CHECK(stale->load());
    fail = false;
    component->OnEvent(ftxui::Event::Custom);
    CHECK(builds == 3);
    CHECK_FALSE(stale->load());

    // Through a render too: the throw stays inside (out of Render it left
    // FTXUI's latch set, and no frame rebuilt again), the old child draws,
    // and the next frame retries.
    stale->store(true);
    fail = true;
    std::string drawn;
    CHECK_NOTHROW(drawn = minimal::testing::RenderFrame(component, 20, 1));
    CHECK(drawn.find("built") != std::string::npos);
    CHECK(stale->load());
    fail = false;
    CHECK(minimal::testing::RenderFrame(component, 20, 1).find("built") != std::string::npos);
    CHECK(builds == 5);
    CHECK_FALSE(stale->load());
}
