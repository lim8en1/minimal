// PerTabPromptEditors / MakePerTabPromptEditor: the per-tab prompt editor
// host. The mechanics it exists for -- FTXUI's InputOption binds content/
// cursor_position by POINTER at construction, so one shared editor can never
// follow tab switches -- are exercised here at the same rendered-screen tier
// as prompt_editor_test.cpp: two tabs, two states, one stable host component.

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <fstream>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/testing/temp_dir.hpp"
#include "prompt_editor_factory.hpp"
#include "prompt_editor_fixture.hpp"

#include "minimal/client/ui_policy.hpp"
#include "minimal/client/view/prompt_host.hpp"

namespace minimal::client {
namespace {

namespace ftx = ftxui;   // shorthand alias, like view_factory_test's ftx::Event

const Theme& TestTheme() {
    static const Theme theme =
        Theme::Parse(R"({"name": "test", "colors": {"error": "#f00"}})",
                     ColorDepth::Truecolor);
    return theme;
}

std::string ToText(ftxui::Component& component, int width, int height) {
    auto element = component->Render();
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width),
                                        ftxui::Dimension::Fixed(height));
    ftxui::Render(screen, element);
    return screen.ToString();
}

// A test-local focused-tab source stands in for AppState::FocusedTabId (the
// host's resolution rule is what is under test, not AppState's focus
// tracking); the editors are the bundled plugin's, over one fake host.
struct Harness {
    PerTabPromptEditors tabs;
    std::string focused;
    std::vector<std::string> submitted;
    minimal_test::FakeEditorHost& fake = minimal_test::NewFakeEditorHost();
    ftxui::Component host;

    explicit Harness(Theme theme_) : theme(std::move(theme_)) {
        fake.on_text = [this](const std::string& text) { submitted.push_back(text); };
        tabs.SetBuilder([this] {
            built.push_back("built:" + focused);
            return prompt_editor::Factory().Make(fake, theme);
        });
        host = MakePerTabPromptEditor(tabs, [this] { return focused; });
    }

    std::string Text(const std::string& tab) { return tabs.Editor(tab)->Text(); }

    void Type(const std::string& text) {
        for (const char c : text) {
            REQUIRE(host->OnEvent(ftx::Event::Character(std::string(1, c))));
        }
    }

    Theme theme;
    std::vector<std::string> built;   // "built:<tab>" per factory invocation
};

}  // namespace

TEST_CASE("PerTabPromptEditors: drafts are per-tab", "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    h.focused = "A";

    h.Type("tab a draft");
    // No frame has rendered yet: lazy build happens on the first event/render
    // resolution, and the event MUST have landed in A's fresh state.
    REQUIRE(h.Text("A") == "tab a draft");

    h.focused = "B";   // switch tabs: A's draft must survive untouched
    h.Type("tab b");
    CHECK(h.Text("A") == "tab a draft");
    CHECK(h.Text("B") == "tab b");

    h.focused = "A";   // and back: the draft is exactly where typing left it
    CHECK(h.Text("A") == "tab a draft");
}

TEST_CASE("PerTabPromptEditors: one factory invocation per tab, lazily",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());

    // Nothing built before first use -- a tab that never shows a prompt
    // never pays for one.
    CHECK(h.built.empty());
    ToText(h.host, 40, 3);   // a render resolves the pre-tab "" entry
    REQUIRE(h.built == std::vector<std::string>{"built:"});

    h.focused = "A";
    h.Type("x");
    REQUIRE(h.built == std::vector<std::string>{"built:", "built:A"});

    h.focused = "B";
    h.Type("y");
    REQUIRE(h.built == std::vector<std::string>{"built:", "built:A", "built:B"});

    // Re-resolving an already-built tab builds nothing new.
    h.focused = "A";
    CHECK(ToText(h.host, 40, 3).find("x") != std::string::npos);
    REQUIRE(h.built == std::vector<std::string>{"built:", "built:A", "built:B"});
}

TEST_CASE("PerTabPromptEditors: submit routes through the focused tab's state",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    h.focused = "A";
    h.Type("from a");
    h.focused = "B";
    h.Type("from b");
    REQUIRE(h.host->OnEvent(ftx::Event::Return));

    // The submit callback received ONLY B's content -- A's draft stayed a
    // draft (per-tab content bound by pointer, the whole point of the host).
    REQUIRE(h.submitted == std::vector<std::string>{"from b"});
    CHECK(h.Text("B").empty());
    CHECK(h.Text("A") == "from a");
}

TEST_CASE("PerTabPromptEditors: undo is per tab", "[prompt_editor][per_tab][undo]") {
    Harness h(TestTheme());
    h.focused = "A";
    h.Type("alpha");
    h.focused = "B";
    h.Type("beta");
    // Undo in B reverts only B's draft.
    REQUIRE(h.host->OnEvent(ftx::Event::Character("\x1bz")));   // alt+z
    CHECK(h.Text("B").empty());
    CHECK(h.Text("A") == "alpha");
}

TEST_CASE("PerTabPromptEditors: the shared history is app-scoped, the cursor per editor",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    PromptHistory hist;
    h.fake.history = &hist;
    auto& own = h.host;

    h.focused = "A";
    own->OnEvent(ftx::Event::Character("o"));
    REQUIRE(own->OnEvent(ftx::Event::Return));   // records into the shared timeline
    h.focused = "B";
    // B's editor has never typed anything, but up-arrow recalls the
    // app-scoped timeline: one history, not one per tab.
    REQUIRE(own->OnEvent(ftx::Event::ArrowUp));
    CHECK(h.Text("B") == "o");
}

TEST_CASE("PerTabPromptEditors: browsing in one tab does not clobber another "
          "tab's draft",
          "[prompt_editor][per_tab][regression]") {
    // THE BUG: PromptHistory's cursor/draft used to live on the shared
    // PromptHistory instance itself, even though it is read/written against
    // a per-tab PromptEditorState::content. Browsing in A, switching to B,
    // and typing a fresh draft there used to leave A's browse cursor armed --
    // arrowing in B then overwrote B's untouched draft with A's history
    // state instead of B's own.
    Harness h(TestTheme());
    PromptHistory hist;
    h.fake.history = &hist;
    auto& own = h.host;

    h.focused = "A";
    own->OnEvent(ftx::Event::Character("o"));
    REQUIRE(own->OnEvent(ftx::Event::Return));   // seed the shared timeline
    own->OnEvent(ftx::Event::Character("p"));
    REQUIRE(own->OnEvent(ftx::Event::Return));
    REQUIRE(own->OnEvent(ftx::Event::ArrowUp));  // A starts browsing...
    REQUIRE(own->OnEvent(ftx::Event::ArrowUp));  // ...and walks to the OLDER entry
    CHECK(h.Text("A") == "o");

    h.focused = "B";   // switch tabs mid-browse, without arrowing back down
    own->OnEvent(ftx::Event::Character("b"));
    REQUIRE(h.Text("B") == "b");

    // B never browsed: Up/Down here must walk B's own (fresh) browse state,
    // not resume A's -- and must never discard "b".
    REQUIRE(own->OnEvent(ftx::Event::ArrowUp));
    CHECK(h.Text("B") == "p");   // B's walk starts at the newest
    REQUIRE(own->OnEvent(ftx::Event::ArrowDown));
    CHECK(h.Text("B") == "b");   // restores B's own draft

    // A's browse POSITION is untouched by B's activity: Down from the older
    // entry walks to the newer one (a reset position would leave "o" be),
    // and Down again returns A's own (empty) draft.
    h.focused = "A";
    CHECK(h.Text("A") == "o");
    REQUIRE(own->OnEvent(ftx::Event::ArrowDown));
    CHECK(h.Text("A") == "p");
    REQUIRE(own->OnEvent(ftx::Event::ArrowDown));
    CHECK(h.Text("A").empty());
}

TEST_CASE("PerTabPromptEditors: ForgetTab drops the state and the editor together",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    h.focused = "A";
    h.Type("doomed draft");
    h.tabs.ForgetTab("A");

    // The state is gone -- and re-resolving the tab rebuilds a FRESH one
    // (no resurrected draft from a stale editor whose closures had captured
    // the erased node's address).
    h.focused = "A";
    CHECK(h.Text("A").empty());
    CHECK(h.built.size() == 2);   // rebuilt exactly once more
}

TEST_CASE("PerTabPromptEditors: the pre-tab editor serves the empty app",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    h.focused = "";   // no tab at all -- the startup frame's posture

    h.Type("pre-tab typing");
    REQUIRE(h.Text("") == "pre-tab typing");
    REQUIRE(h.host->OnEvent(ftx::Event::Return));
    CHECK(h.submitted == std::vector<std::string>{"pre-tab typing"});
}

TEST_CASE("PerTabPromptEditors: WantsFrames peeks without building",
          "[prompt_editor][per_tab]") {
    Harness h(TestTheme());
    // Nothing built: absent means "not armed", and no editor is built by a
    // cross-thread peek.
    CHECK_FALSE(h.tabs.WantsFrames("nowhere"));
    CHECK_FALSE(h.tabs.Built("nowhere"));
    CHECK(h.built.empty());
}

namespace {

// An editor whose every call throws: the host contains each one and answers
// "not claimed / not consumed / nothing armed".
class ThrowingEditor final : public plugins::PromptEditor {
public:
    ThrowingEditor()
        : component_(ftxui::CatchEvent(ftxui::Renderer([] { return ftxui::text("x"); }),
                                       [](const ftxui::Event&) -> bool {
                                           throw std::runtime_error("OnEvent boom");
                                       })) {}
    ftxui::Component component() override { return component_; }
    std::string Text() const override { return {}; }
    void SetText(const std::string&) override {}
    bool Claims(const ftxui::Event&) const override { throw std::runtime_error("Claims boom"); }
    bool WantsFrames() const override { throw std::runtime_error("WantsFrames boom"); }

private:
    ftxui::Component component_;
};

}  // namespace

TEST_CASE("PerTabPromptEditors: an editor that throws is contained, call by call",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    tabs.SetBuilder([] { return std::make_unique<ThrowingEditor>(); });
    // Claims never builds: an unbuilt tab's editor claims nothing.
    CHECK_FALSE(tabs.Claims("A", ftx::Event::Character("a")));
    CHECK_FALSE(tabs.Built("A"));

    auto host = MakePerTabPromptEditor(tabs, [] { return std::string("A"); });
    bool consumed = true;
    CHECK_NOTHROW(consumed = host->OnEvent(ftx::Event::Character("a")));
    CHECK_FALSE(consumed);
    REQUIRE(tabs.Built("A"));
    bool claimed = true;
    CHECK_NOTHROW(claimed = tabs.Claims("A", ftx::Event::Character("a")));
    CHECK_FALSE(claimed);
    bool wants = true;
    CHECK_NOTHROW(wants = tabs.WantsFrames("A"));
    CHECK_FALSE(wants);
}

TEST_CASE("PerTabPromptEditors: a factory that throws leaves the tab without an editor",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    int attempts = 0;
    tabs.SetBuilder([&]() -> std::unique_ptr<plugins::PromptEditor> {
        ++attempts;
        throw std::runtime_error("boom");
    });
    CHECK(tabs.Resolve("A") == nullptr);
    CHECK(tabs.Editor("A") == nullptr);
    CHECK_FALSE(tabs.Built("A"));
    CHECK(tabs.Failed("A"));
    // Once per tab: every render and key resolves the editor, and a retry
    // ran the failing factory (and logged) at frame rate.
    CHECK(attempts == 1);

    // The host's row says so instead of rendering blank.
    auto host = MakePerTabPromptEditor(tabs, [] { return std::string("A"); });
    CHECK(ToText(host, 60, 1).find("failed to start") != std::string::npos);
    CHECK(attempts == 1);

    // Forgetting the tab forgets the failure; another tab tries afresh.
    tabs.ForgetTab("A");
    CHECK_FALSE(tabs.Failed("A"));
    CHECK(tabs.Resolve("B") == nullptr);
    CHECK(attempts == 2);
}

namespace {

// An editor whose plugin calls reach back into the host, as a real one may:
// none of them may run under the host's map lock.
class ReentrantEditor final : public plugins::PromptEditor {
public:
    ReentrantEditor(PerTabPromptEditors& tabs, std::string tab, bool* destroyed)
        : tabs_(tabs), tab_(std::move(tab)), destroyed_(destroyed),
          component_(ftxui::Renderer([] { return ftxui::text("x"); })) {}
    ~ReentrantEditor() override { *destroyed_ = true; }
    ftxui::Component component() override { return component_; }
    std::string Text() const override { return {}; }
    void SetText(const std::string&) override {}
    bool Claims(const ftxui::Event&) const override {
        // A claim that closes its own tab: the editor must outlive the call.
        tabs_.ForgetTab(tab_);
        return !*destroyed_;
    }
    bool WantsFrames() const override { return tabs_.Built(tab_); }

private:
    PerTabPromptEditors& tabs_;
    std::string tab_;
    bool* destroyed_;
    ftxui::Component component_;
};

}  // namespace

TEST_CASE("PerTabPromptEditors: plugin code runs outside the host's lock",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    bool destroyed = false;
    int builds = 0;
    tabs.SetBuilder([&]() -> std::unique_ptr<plugins::PromptEditor> {
        ++builds;
        // A factory resolving its own tab gets nothing, not a recursion
        // (nor a deadlock on the lock the build used to run under).
        CHECK(tabs.Editor("A") == nullptr);
        return std::make_unique<ReentrantEditor>(tabs, "A", &destroyed);
    });
    REQUIRE(tabs.Editor("A") != nullptr);
    CHECK(builds == 1);

    // WantsFrames reaching back into the host does not deadlock.
    CHECK(tabs.WantsFrames("A"));

    // Claims closing its own tab: alive through the call, gone after it.
    CHECK(tabs.Claims("A", ftx::Event::Character("a")));
    CHECK(destroyed);
    CHECK_FALSE(tabs.Built("A"));
}

namespace {

// An editor whose key handler closes its own tab, as a submitted
// /detach-session does from inside the editor's OnEvent, then goes on
// touching the state it owns -- the bundled editor clears its draft after
// SubmitLine returns.
class SelfClosingEditor final : public plugins::PromptEditor {
public:
    SelfClosingEditor(PerTabPromptEditors& tabs, std::string tab, bool* destroyed,
                      bool* alive_after)
        : destroyed_(destroyed) {
        component_ = ftxui::CatchEvent(
            ftxui::Renderer([] { return ftxui::text("x"); }),
            [this, &tabs, tab = std::move(tab), alive_after](const ftxui::Event&) {
                tabs.ForgetTab(tab);
                *alive_after = !*destroyed_;
                draft_.clear();   // the write a destroyed editor made into freed memory
                return true;
            });
    }
    ~SelfClosingEditor() override { *destroyed_ = true; }
    ftxui::Component component() override { return component_; }
    std::string Text() const override { return draft_; }
    void SetText(const std::string& text) override { draft_ = text; }
    bool Claims(const ftxui::Event&) const override { return false; }
    bool WantsFrames() const override { return false; }

private:
    bool* destroyed_;
    std::string draft_ = "a draft";
    ftxui::Component component_;
};

// An editor whose render throws.
class ThrowingRenderEditor final : public plugins::PromptEditor {
public:
    ThrowingRenderEditor()
        : component_(ftxui::Renderer(
              []() -> ftxui::Element { throw std::runtime_error("Render boom"); })) {}
    ftxui::Component component() override { return component_; }
    std::string Text() const override { return {}; }
    void SetText(const std::string&) override {}
    bool Claims(const ftxui::Event&) const override { return false; }
    bool WantsFrames() const override { return false; }

private:
    ftxui::Component component_;
};

}  // namespace

TEST_CASE("PerTabPromptEditors: a key that closes its own tab keeps the editor through the handler",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    bool destroyed = false;
    bool alive_after = false;
    tabs.SetBuilder([&]() -> std::unique_ptr<plugins::PromptEditor> {
        return std::make_unique<SelfClosingEditor>(tabs, "A", &destroyed, &alive_after);
    });
    auto host = MakePerTabPromptEditor(tabs, [] { return std::string("A"); });
    CHECK(host->OnEvent(ftx::Event::Return));
    // Alive while its handler ran, released once the call returned.
    CHECK(alive_after);
    CHECK(destroyed);
    CHECK_FALSE(tabs.Built("A"));
}

TEST_CASE("PerTabPromptEditors: a throwing render costs the editor row, not the TUI",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    tabs.SetBuilder([] { return std::make_unique<ThrowingRenderEditor>(); });
    auto host = MakePerTabPromptEditor(tabs, [] { return std::string("A"); });
    std::string text;
    CHECK_NOTHROW(text = ToText(host, 60, 1));
    CHECK(text.find("failed to render") != std::string::npos);
}

TEST_CASE("PerTabPromptEditors: a tab forgotten while its editor is built gets none",
          "[prompt_editor][per_tab]") {
    PerTabPromptEditors tabs;
    bool destroyed = false;
    tabs.SetBuilder([&]() -> std::unique_ptr<plugins::PromptEditor> {
        tabs.ForgetTab("A");   // the tab closed meanwhile
        return std::make_unique<ReentrantEditor>(tabs, "A", &destroyed);
    });
    CHECK(tabs.Editor("A") == nullptr);
    CHECK(destroyed);   // the discarded build is released
    CHECK_FALSE(tabs.Built("A"));
    CHECK_FALSE(tabs.Failed("A"));
}

TEST_CASE("PerTabPromptEditors: a browse position trimmed away restarts browsing",
          "[prompt_editor][per_tab][history]") {
    // Seq-numbered positions: another tab recording past the bound cannot
    // leave this tab pointing at an unrelated line.
    Harness h(TestTheme());
    PromptHistory hist;
    h.fake.history = &hist;
    hist.Record("oldest");
    h.focused = "A";
    REQUIRE(h.host->OnEvent(ftx::Event::ArrowUp));
    REQUIRE(h.Text("A") == "oldest");
    for (std::size_t i = 0; i < minimal::client::kMaxPromptHistoryEntries; ++i) {
        hist.Record("newer " + std::to_string(i));
    }
    // "oldest" is gone: Up starts over from the newest entry.
    REQUIRE(h.host->OnEvent(ftx::Event::ArrowUp));
    CHECK(h.Text("A") ==
          "newer " + std::to_string(minimal::client::kMaxPromptHistoryEntries - 1));
}

TEST_CASE("PerTabPromptEditors: past a trimmed position Down walks on and the draft survives",
          "[prompt_editor][per_tab][history]") {
    Harness h(TestTheme());
    PromptHistory hist;
    h.fake.history = &hist;
    hist.Record("oldest");
    h.focused = "A";
    h.Type("my draft");
    REQUIRE(h.host->OnEvent(ftx::Event::ArrowUp));
    REQUIRE(h.Text("A") == "oldest");
    for (std::size_t i = 0; i < minimal::client::kMaxPromptHistoryEntries; ++i) {
        hist.Record("newer " + std::to_string(i));
    }
    // Down from the trimmed position: the oldest entry still there...
    REQUIRE(h.host->OnEvent(ftx::Event::ArrowDown));
    CHECK(h.Text("A") == "newer 0");
    // ...and the draft the browse started from is still at the end of it.
    for (std::size_t i = 1; i < minimal::client::kMaxPromptHistoryEntries; ++i) {
        REQUIRE(h.host->OnEvent(ftx::Event::ArrowDown));
    }
    REQUIRE(h.host->OnEvent(ftx::Event::ArrowDown));
    CHECK(h.Text("A") == "my draft");
}

}  // namespace minimal::client

TEST_CASE("prompt history persists across instances, newest last", "[prompt_editor][history]") {
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "prompt_history.json";
    {
        minimal::client::PromptHistory first;
        first.PersistTo(path);   // no file yet: starts empty
        CHECK(first.Entries().empty());
        first.Record("one");
        first.Record("two\nlines");
    }
    minimal::client::PromptHistory second;
    second.Record("typed before load");   // this run's entries follow the loaded ones
    second.PersistTo(path);
    REQUIRE(second.Entries().size() == 3);
    CHECK(second.Entries()[0] == "one");
    CHECK(second.Entries()[1] == "two\nlines");
    CHECK(second.Entries()[2] == "typed before load");
}

TEST_CASE("prompt history: a file it cannot read is left alone, not overwritten",
          "[prompt_editor][history]") {
    // Over the read cap (or unreadable): the next submit used to rewrite the
    // file with this run's lines only.
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "prompt_history.json";
    const std::string big(minimal::client::kMaxPromptHistoryReadBytes + 1, ' ');
    { std::ofstream(path) << big; }
    minimal::client::PromptHistory hist;
    hist.PersistTo(path);
    hist.Record("not saved over it");
    CHECK(std::filesystem::file_size(path) == big.size());
}

TEST_CASE("prompt history: a file that is not a history is left alone, not overwritten",
          "[prompt_editor][history]") {
    // Readable but malformed (or not an array): persistence was armed before
    // the shape was checked, and the next submit wrote this run's lines over
    // the user's bytes.
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "prompt_history.json";
    for (const std::string& original : {std::string("[\"one\", "), std::string("{\"a\": 1}")}) {
        { std::ofstream(path) << original; }
        minimal::client::PromptHistory hist;
        hist.PersistTo(path);
        hist.Record("not saved over it");
        std::ifstream in(path);
        const std::string after((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(after == original);
    }
}

TEST_CASE("prompt history: one line over the byte budget is left out, not everything",
          "[prompt_editor][history]") {
    // The newest-first scan stopped at the first line that did not fit: an
    // oversized newest line saved an empty history.
    minimal::testing::TempDir dir;
    const auto path = dir.path() / "prompt_history.json";
    {
        minimal::client::PromptHistory hist;
        hist.PersistTo(path);
        hist.Record("older");
        hist.Record(std::string(minimal::client::kMaxPromptHistoryFileBytes + 1, 'x'));
    }
    minimal::client::PromptHistory reloaded;
    reloaded.PersistTo(path);
    CHECK(reloaded.Entries() == std::vector<std::string>{"older"});
    // What the user typed, verbatim: its owner's alone (it was 0644).
    const auto perms = std::filesystem::status(path).permissions();
    CHECK((perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
          std::filesystem::perms::none);
}

TEST_CASE("prompt history: a front trim moves FirstSeq, never renumbers",
          "[prompt_editor][history]") {
    minimal::client::PromptHistory hist;
    for (std::size_t i = 0; i < minimal::client::kMaxPromptHistoryEntries + 3; ++i) {
        hist.Record("line " + std::to_string(i));
    }
    CHECK(hist.Entries().size() == minimal::client::kMaxPromptHistoryEntries);
    CHECK(hist.FirstSeq() == 3);
    CHECK(hist.Entries().front() == "line 3");
}


TEST_CASE("MentionQuerySlots: only arming asks; a waiting frame does not resubmit",
          "[prompt_editor][mention]") {
    // Poll answered "nothing yet" both when it armed a slot and while one was
    // in flight, and the suggestor submitted on every such answer: the
    // editor polls each frame while its query is pending, so every frame
    // queued another SuggestPaths RPC.
    using Slots = minimal::client::MentionQuerySlots;
    using Kind = Slots::Polled::Kind;
    Slots slots;
    const auto t0 = Slots::Clock::time_point{} + std::chrono::hours(1);
    const auto armed = slots.Poll("t1", "s", "src", t0);
    CHECK(armed.kind == Kind::kSubmit);
    CHECK(slots.Poll("t1", "s", "src", t0 + std::chrono::milliseconds(16)).kind == Kind::kWaiting);
    CHECK(slots.Poll("t1", "s", "src", t0 + std::chrono::milliseconds(32)).kind == Kind::kWaiting);

    slots.Complete("t1", armed.query, {"src/"});
    const auto answer = slots.Poll("t1", "s", "src", t0 + std::chrono::milliseconds(48));
    REQUIRE(answer.kind == Kind::kAnswer);
    CHECK(answer.answer == std::vector<std::string>{"src/"});

    // A duplicate answer for the consumed query is dropped: it would hand the
    // editor an answer it already used. The next poll asks afresh.
    slots.Complete("t1", armed.query, {"stale/"});
    CHECK(slots.Poll("t1", "s", "src", t0 + std::chrono::milliseconds(64)).kind == Kind::kSubmit);
}

TEST_CASE("MentionQuerySlots: an answer from another scope, or a forgotten query, is not taken",
          "[prompt_editor][mention]") {
    // Keyed by (tab, prefix) alone: the tab's shown member changed (or a
    // sessionless tab got its session) and the old scope's answer for the
    // same prefix was delivered as the new query's; so was a late answer to
    // a query Forget dropped once the slot was armed again.
    using Slots = minimal::client::MentionQuerySlots;
    using Kind = Slots::Polled::Kind;
    Slots slots;
    const auto t0 = Slots::Clock::time_point{} + std::chrono::hours(1);
    const auto first = slots.Poll("t1", "session:a", "src", t0);
    REQUIRE(first.kind == Kind::kSubmit);
    const auto second = slots.Poll("t1", "session:b", "src", t0);
    REQUIRE(second.kind == Kind::kSubmit);
    slots.Complete("t1", first.query, {"a-only/"});
    CHECK(slots.Poll("t1", "session:b", "src", t0).kind == Kind::kWaiting);

    slots.Forget("t1");
    const auto again = slots.Poll("t1", "session:b", "src", t0);
    REQUIRE(again.kind == Kind::kSubmit);
    slots.Complete("t1", second.query, {"forgotten/"});
    CHECK(slots.Poll("t1", "session:b", "src", t0).kind == Kind::kWaiting);
    slots.Complete("t1", again.query, {"b/"});
    const auto answer = slots.Poll("t1", "session:b", "src", t0);
    REQUIRE(answer.kind == Kind::kAnswer);
    CHECK(answer.answer == std::vector<std::string>{"b/"});
}

TEST_CASE("MentionQuerySlots: an unanswered query is asked again past the retry bound",
          "[prompt_editor][mention]") {
    // Suggestion jobs are droppable: a full RPC queue evicts the oldest, and
    // an evicted job never calls Complete. Only that call cleared the slot,
    // so the query stayed in flight for good and the @ list never opened.
    using Slots = minimal::client::MentionQuerySlots;
    using Kind = Slots::Polled::Kind;
    Slots slots;
    const auto t0 = Slots::Clock::time_point{} + std::chrono::hours(1);
    const auto armed = slots.Poll("t1", "s", "", t0);
    REQUIRE(armed.kind == Kind::kSubmit);
    CHECK(slots.Poll("t1", "s", "", t0 + minimal::client::kMentionQueryRetryAfter / 2).kind ==
          Kind::kWaiting);
    const auto retried = slots.Poll("t1", "s", "", t0 + minimal::client::kMentionQueryRetryAfter);
    CHECK(retried.kind == Kind::kSubmit);
    CHECK(retried.query == armed.query);   // the same query, asked again
    // Either job's answer, the retried one's or the slow original's, lands.
    slots.Complete("t1", armed.query, {"README.md"});
    CHECK(slots.Poll("t1", "s", "", t0 + minimal::client::kMentionQueryRetryAfter * 2).kind ==
          Kind::kAnswer);
}
