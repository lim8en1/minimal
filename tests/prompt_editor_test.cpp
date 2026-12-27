// Behavior tier for the prompt editor (src/client/view/prompt_editor.cpp):
// newline-key handling and the soft-wrapped render, exercised through the
// real component (MakePromptEditor) with a rendered screen -- the same tier
// checklist_view_test uses for its panel view.
//
// The newline cases are the point: Alt+Enter's several wire encodings must
// insert a newline while PLAIN Enter must submit, byte for byte -- a parser
// that gained CSI-u but lost plain \r would be a regression wearing a
// feature's clothes. The render cases lock in the soft wrap: FTXUI's Input
// renders one terminal row per logical line, so a long prompt used to scroll
// horizontally and could not be reviewed before sending.
//
// The wrap width comes from FTXUI's Terminal::Size() at render time; with
// stdout a pipe (CI, ctest) that is the 80x24 fallback, so multi-row
// assertions hold for any terminal narrower than the fixture's 1000 columns.

#include <catch2/catch_test_macros.hpp>
#include <ftxui/screen/terminal.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "../plugins/client/prompt-editor/policy.hpp"
#include "prompt_editor_factory.hpp"
#include "prompt_editor_fixture.hpp"
#include "minimal/client/view/prompt_host.hpp"

using minimal::client::ColorDepth;
using minimal_test::MakeTestPromptEditor;
using minimal::client::prompt_editor::PromptEditorState;
using minimal::client::prompt_editor::PromptUndo;
using minimal::client::Theme;

namespace {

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

}  // namespace

TEST_CASE("PromptEditor: Alt+Enter (ESC CR) inserts a newline", "[prompt_editor]") {
    PromptEditorState state;
    state.content = "ab";
    state.cursor_position = 1;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    CHECK(editor->OnEvent(ftxui::Event::Character("\x1b\r")));
    CHECK(state.content == "a\nb");
    CHECK(state.cursor_position == 2);
    CHECK(state.content == "a\nb");   // not submitted: the draft survives
}

TEST_CASE("PromptEditor: Alt+Enter (ESC LF) inserts a newline", "[prompt_editor]") {
    PromptEditorState state;
    state.content = "ab";
    state.cursor_position = 2;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    CHECK(editor->OnEvent(ftxui::Event::Character("\x1b\n")));
    CHECK(state.content == "ab\n");
    CHECK(state.cursor_position == 3);
}

TEST_CASE("PromptEditor: CSI-u alt/shift enter encodings insert a newline",
          "[prompt_editor]") {
    // The kitty keyboard protocol (\x1b[13;{mod}u) and xterm modifyOtherKeys
    // (\x1b[27;{mod};13~) forms: the encodings a terminal reports when it
    // DOES distinguish Option/Shift+Enter.
    for (const std::string bytes :
         {"\x1b[13;3u", "\x1b[13;2u", "\x1b[27;3;13~", "\x1b[27;2;13~"}) {
        SECTION(std::string("encoding ") + bytes) {
            PromptEditorState state;
            state.content = "ab";
            state.cursor_position = 1;
            auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

            CHECK(editor->OnEvent(ftxui::Event::Special(bytes)));
            CHECK(state.content == "a\nb");
        }
    }
}

TEST_CASE("PromptEditor: key_matches overrides the default Alt+Enter list",
          "[prompt_editor]") {
    // The "prompt.newline" rebind path (tui_app.cpp wires the keymap
    // here): a null callback (every test above) falls back to the hardcoded
    // default; a non-null one replaces it entirely, so a spec that ISN'T in
    // the default list can insert a newline (via InsertNewlineAtCursor,
    // splicing at the cursor), and Alt+Enter -- no longer recognized once
    // overridden -- falls through to the Input's plain-character handling
    // instead (the raw ESC/CR bytes get typed in verbatim, not a clean
    // newline split).
    const auto only_ctrl_n = [](std::string_view action, const ftxui::Event& event) {
        return action == "prompt.newline" &&
               event == ftxui::Event::Special(std::string(1, '\x0E'));  // ctrl+n
    };

    PromptEditorState alt_enter_state;
    alt_enter_state.content = "ab";
    alt_enter_state.cursor_position = 1;
    auto alt_enter_editor = MakeTestPromptEditor(TestTheme(), alt_enter_state, {}, {}, {}, nullptr,
                                             nullptr, nullptr, nullptr, nullptr, only_ctrl_n);
    CHECK(alt_enter_editor->OnEvent(ftxui::Event::Character("\x1b\r")));  // consumed as plain text
    CHECK(alt_enter_state.content != "a\nb");   // NOT the newline-insert splice anymore

    PromptEditorState ctrl_n_state;
    ctrl_n_state.content = "ab";
    ctrl_n_state.cursor_position = 1;
    auto ctrl_n_editor = MakeTestPromptEditor(TestTheme(), ctrl_n_state, {}, {}, {}, nullptr, nullptr,
                                          nullptr, nullptr, nullptr, only_ctrl_n);
    CHECK(ctrl_n_editor->OnEvent(ftxui::Event::Special(std::string(1, '\x0E'))));
    CHECK(ctrl_n_state.content == "a\nb");
}

TEST_CASE("PromptEditor: plain Enter submits and clears", "[prompt_editor]") {
    PromptEditorState state;
    state.content = "hello";
    state.cursor_position = 5;
    std::string submitted;
    auto editor = MakeTestPromptEditor(TestTheme(), state,
                                   [&](const std::string& text) { submitted = text; }, {}, {});

    CHECK(editor->OnEvent(ftxui::Event::Return));
    CHECK(submitted == "hello");
    CHECK(state.content.empty());
}

TEST_CASE("PromptEditor: plain Enter on an empty buffer submits nothing",
          "[prompt_editor]") {
    PromptEditorState state;
    bool called = false;
    auto editor = MakeTestPromptEditor(TestTheme(), state,
                                   [&](const std::string&) { called = true; },
                                   [&](const std::string&) { called = true; }, {});

    CHECK(editor->OnEvent(ftxui::Event::Return));
    CHECK_FALSE(called);
    CHECK(state.content.empty());
}

TEST_CASE("PromptEditor: a full row leaves the caret a cell inside the width",
          "[prompt_editor]") {
    // A row as wide as the space after the gutter put the caret (and the
    // terminal cursor) one cell past the right edge. Rows wrap one column
    // short instead. The width is whatever Terminal::Size() reports here.
    const int width = ftxui::Terminal::Size().dimx;
    REQUIRE(width > 8);
    PromptEditorState state;
    state.content = std::string(static_cast<std::size_t>(width - 2), 'x');
    state.cursor_position = static_cast<int>(state.content.size());
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    const std::string rendered = ToText(editor, width, 10);
    // The first text row is the one the prompt marker opens (a border row
    // sits above it).
    const std::size_t marker = rendered.find("\u276F");
    REQUIRE(marker != std::string::npos);
    const std::size_t first_row_end = rendered.find('\n', marker);
    const std::string first_row = rendered.substr(marker, first_row_end - marker);
    CHECK(static_cast<int>(std::count(first_row.begin(), first_row.end(), 'x')) == width - 3);
}

TEST_CASE("PromptEditor: the soft-wrapped body renders one row per visual line",
          "[prompt_editor]") {
    // 1000 columns is wider than any real terminal the fallback could miss:
    // whatever width Terminal::Size() reports (< 1000), the content wraps to
    // more than one visual row.
    PromptEditorState state;
    state.content = std::string(1000, 'x');
    state.cursor_position = 0;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    const std::string rendered = ToText(editor, 80, 20);
    int x_rows = 0;
    std::size_t pos = 0;
    while (pos < rendered.size()) {
        const std::size_t newline = rendered.find('\n', pos);
        const std::string line =
            rendered.substr(pos, newline == std::string::npos ? std::string::npos
                                                              : newline - pos);
        if (line.find('x') != std::string::npos) ++x_rows;
        if (newline == std::string::npos) break;
        pos = newline + 1;
    }
    CHECK(x_rows >= 2);
    // Half-screen cap (24-line fallback -> 12) bounds the editor even for a
    // draft this long; the visible rows cannot exceed it.
    CHECK(x_rows <= 12);
}

TEST_CASE("PromptEditor: a tall draft's window moves only when the caret leaves it",
          "[prompt_editor]") {
    // 30 short lines against the 12-row window (half the 24-line fallback):
    // moving the caret up inside the window must not scroll it, or the rows
    // below the caret are never visible.
    PromptEditorState state;
    for (int i = 1; i <= 30; ++i) {
        if (i > 1) state.content += '\n';
        state.content += (i < 10 ? "line0" : "line") + std::to_string(i);
    }
    state.cursor_position = static_cast<int>(state.content.size());
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    std::string rendered = ToText(editor, 80, 20);
    CHECK(rendered.find("line30") != std::string::npos);
    CHECK(rendered.find("line18") == std::string::npos);
    CHECK(rendered.find("\u2191") != std::string::npos);   // rows hidden above

    // Up into the window: it stays, line30 still in view.
    state.cursor_position = static_cast<int>(state.content.find("line25"));
    rendered = ToText(editor, 80, 20);
    CHECK(rendered.find("line30") != std::string::npos);
    CHECK(rendered.find("line19") != std::string::npos);

    // Above it: the window follows to the caret, and says rows hide below.
    state.cursor_position = static_cast<int>(state.content.find("line05"));
    rendered = ToText(editor, 80, 20);
    // Not from "l": the painted caret's style codes sit after it.
    CHECK(rendered.find("ine05") != std::string::npos);
    CHECK(rendered.find("line30") == std::string::npos);
    CHECK(rendered.find("\u2193") != std::string::npos);
}

TEST_CASE("PromptEditor: an empty prompt renders the placeholder", "[prompt_editor]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    // Not from "type": the painted caret's style codes sit after the "t".
    const std::string rendered = ToText(editor, 80, 6);
    CHECK(rendered.find("ype here; @ for files") != std::string::npos);
}

TEST_CASE("PromptEditor: a multi-line draft renders each logical line", "[prompt_editor]") {
    PromptEditorState state;
    state.content = "first line\nsecond line";
    state.cursor_position = static_cast<int>(state.content.size());
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    const std::string rendered = ToText(editor, 80, 6);
    CHECK(rendered.find("first line") != std::string::npos);
    CHECK(rendered.find("second line") != std::string::npos);
}

namespace {

ftxui::Event Key(const std::string& spec) {
    const auto events = minimal::client::ParseKeySpec(spec);
    REQUIRE_FALSE(events.empty());
    return events.front();
}

void TypeInto(ftxui::Component& editor, const std::string& text) {
    for (const char c : text) {
        REQUIRE(editor->OnEvent(ftxui::Event::Character(std::string(1, c))));
    }
}

}  // namespace

TEST_CASE("PromptEditor: undo reverts a word at a time, redo re-applies",
          "[prompt_editor][undo]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "hello world");

    // The typed space starts a new step: one undo takes back " world".
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "hello");
    CHECK(state.cursor_position == 5);
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content.empty());
    CHECK(state.cursor_position == 0);

    CHECK(editor->OnEvent(Key("ctrl+alt+z")));
    CHECK(state.content == "hello");
    CHECK(editor->OnEvent(Key("ctrl+alt+z")));
    CHECK(state.content == "hello world");
    CHECK(state.cursor_position == 11);
}

TEST_CASE("PromptEditor: an edit after undo drops the redo stack", "[prompt_editor][undo]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "ab");
    REQUIRE(editor->OnEvent(Key("alt+z")));
    REQUIRE(state.content.empty());
    TypeInto(editor, "c");
    CHECK(state.undo.redo_depth() == 0);
    // Redo has nothing to re-apply, but the key is still consumed (never
    // typed into the prompt as text).
    CHECK(editor->OnEvent(Key("ctrl+alt+z")));
    CHECK(state.content == "c");
}

TEST_CASE("PromptEditor: submit clears the undo history", "[prompt_editor][undo]") {
    PromptEditorState state;
    std::string submitted;
    auto editor = MakeTestPromptEditor(TestTheme(), state,
                                   [&](const std::string& text) { submitted = text; }, {}, {});
    TypeInto(editor, "sent");
    REQUIRE(editor->OnEvent(ftxui::Event::Return));
    REQUIRE(submitted == "sent");
    CHECK(state.undo.undo_depth() == 0);
    CHECK(state.undo.redo_depth() == 0);
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content.empty());
}

TEST_CASE("PromptEditor: kill line and paste are one undo step each", "[prompt_editor][undo]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "abc");
    REQUIRE(editor->OnEvent(ftxui::Event::Character(std::string(1, '\x15'))));   // ctrl+u
    REQUIRE(state.content.empty());
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "abc");

    // A bracketed paste, spaces and all, reverts as a whole.
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    TypeInto(editor, " x y");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    REQUIRE(state.content == "abc x y");
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "abc");
}

TEST_CASE("PromptEditor: a large paste stays linear and undoes as one step",
          "[prompt_editor][undo][paste]") {
    // A bracketed paste is one event per character. Snapshotting and
    // comparing the whole buffer on each made a paste quadratic in its size;
    // now there is one snapshot at its start and one record at its end.
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "head ");
    const std::size_t pasted = 200000;
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    for (std::size_t i = 0; i < pasted; ++i) {
        editor->OnEvent(ftxui::Event::Character(std::string(1, static_cast<char>('a' + i % 26))));
    }
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    REQUIRE(state.content.size() == 5 + pasted);
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "head ");
}

TEST_CASE("PromptEditor: a paste cut off by a modal is still one undo step",
          "[prompt_editor][undo][paste]") {
    // The end marker never reached the editor: OnFocusLost cleared the flag.
    // The paste so far is recorded at the next event.
    PromptEditorState state;
    auto pasting = std::make_shared<bool>(false);
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr,
                                       pasting);
    TypeInto(editor, "a");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    TypeInto(editor, " pasted");
    *pasting = false;   // what OnFocusLost does
    TypeInto(editor, "!");
    REQUIRE(state.content == "a pasted!");
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "a pasted");
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "a");
}

TEST_CASE("PromptEditor: prompt.clear empties the prompt as one undo step",
          "[prompt_editor][undo]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "one two");
    state.cursor_position = 3;   // mid-buffer: both sides go
    state.history_cursor = 0;
    state.list_open = true;
    state.suggestions = {"x"};
    state.completions = {"x"};

    REQUIRE(editor->OnEvent(Key("ctrl+alt+u")));
    CHECK(state.content.empty());
    CHECK(state.cursor_position == 0);
    CHECK_FALSE(state.history_cursor.has_value());
    CHECK_FALSE(state.list_open);
    CHECK(state.suggestions.empty());
    CHECK(state.completions.empty());

    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "one two");
    CHECK(state.cursor_position == 3);

    // Already empty: still consumed, never typed as text.
    REQUIRE(editor->OnEvent(Key("ctrl+alt+u")));
    REQUIRE(editor->OnEvent(Key("ctrl+alt+u")));
    CHECK(state.content.empty());
}

TEST_CASE("PromptEditor: prompt.clear is content mid-paste and follows key_matches",
          "[prompt_editor]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr, nullptr, nullptr,
        [](std::string_view action, const ftxui::Event& event) {
            return action == "prompt.clear" && event == Key("ctrl+alt+x");
        });
    TypeInto(editor, "abc");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    editor->OnEvent(Key("ctrl+alt+x"));
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    CHECK_FALSE(state.content.empty());

    state.content = "abc";
    state.cursor_position = 3;
    editor->OnEvent(Key("ctrl+alt+u"));   // the default key, rebound away
    CHECK(state.content.find("abc") == 0);
    REQUIRE(editor->OnEvent(Key("ctrl+alt+x")));
    CHECK(state.content.empty());
}

namespace {

// The caret cell's paint: CaretStyle's background, or `inverted` when the
// theme leaves its roles unset. Row 0 is the separator above the prompt;
// columns 0-1 are the "❯ " gutter.
bool CaretPaintedAt(ftxui::Component& editor, int x) {
    auto element = editor->Render();
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(6));
    ftxui::Render(screen, element);
    const auto& cell = screen.CellAt(x, 1);
    return cell.inverted || cell.background_color != ftxui::Color::Default;
}

}  // namespace

TEST_CASE("PromptEditor: the caret cell is painted, not only the terminal cursor",
          "[prompt_editor]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});

    SECTION("empty prompt: the placeholder's first cell only") {
        CHECK(CaretPaintedAt(editor, 2));
        CHECK_FALSE(CaretPaintedAt(editor, 3));
    }
    SECTION("mid-line: the glyph under the caret") {
        state.content = "abc";
        state.cursor_position = 1;
        CHECK_FALSE(CaretPaintedAt(editor, 2));
        CHECK(CaretPaintedAt(editor, 3));
        CHECK_FALSE(CaretPaintedAt(editor, 4));
    }
    SECTION("end of line: the cell past the last glyph") {
        state.content = "abc";
        state.cursor_position = 3;
        CHECK_FALSE(CaretPaintedAt(editor, 4));
        CHECK(CaretPaintedAt(editor, 5));
    }
}

TEST_CASE("PromptUndo: a pause or a caret jump starts a new step", "[prompt_editor][undo]") {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    PromptUndo undo;
    undo.Record({"", 0}, PromptUndo::Kind::Insert, 1, false, t0);
    undo.Record({"a", 1}, PromptUndo::Kind::Insert, 2, false, t0 + std::chrono::milliseconds(100));
    CHECK(undo.undo_depth() == 1);
    // Past the coalesce gap.
    undo.Record({"ab", 2}, PromptUndo::Kind::Insert, 3, false, t0 + std::chrono::seconds(3));
    CHECK(undo.undo_depth() == 2);
    // Typing somewhere other than where the run left the caret.
    undo.Record({"abc", 0}, PromptUndo::Kind::Insert, 1, false, t0 + std::chrono::seconds(3));
    CHECK(undo.undo_depth() == 3);
}

TEST_CASE("PromptUndo: the history is capped", "[prompt_editor][undo]") {
    PromptUndo undo;
    const auto now = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < minimal::client::prompt_editor::kMaxUndoSteps + 20; ++i) {
        undo.Record({std::to_string(i), 0}, PromptUndo::Kind::Other, 0, false, now);
    }
    CHECK(undo.undo_depth() == minimal::client::prompt_editor::kMaxUndoSteps);
    // The oldest steps went first.
    std::optional<PromptUndo::Snapshot> last;
    while (auto step = undo.Undo({"current", 0})) last = step;
    REQUIRE(last.has_value());
    CHECK(last->content == "20");
}

TEST_CASE("PromptEditor: a sensitive command's arguments stay out of the history",
          "[prompt_editor][history]") {
    using minimal::client::CommandCatalogEntry;
    auto catalog = std::make_shared<const std::vector<CommandCatalogEntry>>(
        std::vector<CommandCatalogEntry>{
            {"secret", "store a secret", true, false, false, /*sensitive_args=*/true},
            {"model", "pick a model", false, false, true, false}});
    minimal::client::PromptHistory hist;
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, {}, [](const std::string&) {}, {}, [&] { return catalog; },
        nullptr, nullptr, nullptr, &hist);
    const auto submit = [&](const std::string& line) {
        state.content = line;
        state.cursor_position = static_cast<int>(line.size());
        REQUIRE(editor->OnEvent(ftxui::Event::Return));
    };

    submit("/secret set openai sk-live-123");
    submit("/model local/llama");
    CHECK(hist.Entries() == std::vector<std::string>{"/secret", "/model local/llama"});

    // Before the catalog arrives, no /-command's arguments are kept.
    catalog = std::make_shared<const std::vector<CommandCatalogEntry>>();
    submit("/secret set other sk-live-456");
    CHECK(hist.Entries().back() == "/secret");
}

TEST_CASE("PromptEditor: a command the catalog does not list keeps only its name in the history",
          "[prompt_editor][history][security]") {
    // Before the server's list lands the catalog is the client's own entries
    // alone -- not empty, so "no catalog yet" did not apply, and a
    // `/secret set` typed then was an unknown name whose arguments (the
    // secret's value) went to the plaintext history file.
    using minimal::client::CommandCatalogEntry;
    const auto client_only = std::make_shared<const std::vector<CommandCatalogEntry>>(
        std::vector<CommandCatalogEntry>{{"new", "start a new session", false, false, false}});
    minimal::client::PromptHistory hist;
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, {}, [](const std::string&) {}, {}, [&] { return client_only; },
        nullptr, nullptr, nullptr, &hist);
    const auto submit = [&](const std::string& line) {
        state.content = line;
        state.cursor_position = static_cast<int>(line.size());
        REQUIRE(editor->OnEvent(ftxui::Event::Return));
    };

    submit("/secret set openai sk-live-789");
    submit("/new now");
    CHECK(hist.Entries() == std::vector<std::string>{"/secret", "/new now"});
}

TEST_CASE("PromptEditor instance: an open suggestion list claims its keys ahead of bindings",
          "[prompt_editor][claims]") {
    using minimal::client::CommandCatalogEntry;
    auto& host = minimal_test::NewFakeEditorHost();
    const auto catalog = std::make_shared<const std::vector<CommandCatalogEntry>>(
        std::vector<CommandCatalogEntry>{{"pause", "pause the session", true, false}});
    host.catalog = [catalog] { return catalog; };
    auto editor = minimal::client::prompt_editor::Factory().Make(host, TestTheme());
    auto component = editor->component();

    // Closed list: nothing claimed, every key is the bindings' first.
    CHECK_FALSE(editor->Claims(ftxui::Event::Escape));

    editor->SetText("/pa");
    CHECK(editor->Text() == "/pa");
    component->Render();   // the list opens from the render pass
    CHECK(editor->Claims(ftxui::Event::Escape));
    CHECK(editor->Claims(ftxui::Event::Tab));
    CHECK(editor->Claims(ftxui::Event::Return));
    CHECK_FALSE(editor->Claims(ftxui::Event::Character("x")));
}

// The render pass re-derives the command list every frame: Escape that only
// cleared it saw it back on the next frame, and Escape never reached
// turn.cancel while a command name was typed.
TEST_CASE("PromptEditor instance: Escape dismisses the /-command list until the text changes",
          "[prompt_editor][claims]") {
    using minimal::client::CommandCatalogEntry;
    auto& host = minimal_test::NewFakeEditorHost();
    const auto catalog = std::make_shared<const std::vector<CommandCatalogEntry>>(
        std::vector<CommandCatalogEntry>{{"pause", "pause the session", true, false}});
    host.catalog = [catalog] { return catalog; };
    auto editor = minimal::client::prompt_editor::Factory().Make(host, TestTheme());
    auto component = editor->component();

    editor->SetText("/pa");
    component->Render();
    REQUIRE(editor->Claims(ftxui::Event::Escape));
    CHECK(component->OnEvent(ftxui::Event::Escape));
    component->Render();
    CHECK_FALSE(editor->Claims(ftxui::Event::Escape));   // turn.cancel's again
    component->Render();
    CHECK_FALSE(editor->Claims(ftxui::Event::Escape));

    // Typing on re-derives it.
    component->OnEvent(ftxui::Event::Character("u"));
    component->Render();
    CHECK(editor->Claims(ftxui::Event::Escape));
}

TEST_CASE("PromptEditor: Up keeps walking history past a recalled multi-line entry",
          "[prompt_editor][history]") {
    minimal::client::PromptHistory history;
    history.Record("old");
    history.Record("a\nb");
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, nullptr, &history);
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "a\nb");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "old");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content == "a\nb");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content.empty());   // back to the draft
}
