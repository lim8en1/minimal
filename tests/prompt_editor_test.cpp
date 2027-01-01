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
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "chat_surface.hpp"
#include "minimal/client/command_catalog.hpp"
#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/keybindings.hpp"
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
    // overridden -- is no newline: control bytes no action takes are
    // swallowed, never typed in.
    const auto only_ctrl_n = [](std::string_view action, const ftxui::Event& event) {
        return action == "prompt.newline" &&
               event == ftxui::Event::Special(std::string(1, '\x0E'));  // ctrl+n
    };

    PromptEditorState alt_enter_state;
    alt_enter_state.content = "ab";
    alt_enter_state.cursor_position = 1;
    auto alt_enter_editor = MakeTestPromptEditor(TestTheme(), alt_enter_state, {}, {}, {}, nullptr,
                                             nullptr, nullptr, nullptr, only_ctrl_n);
    CHECK(alt_enter_editor->OnEvent(ftxui::Event::Character("\x1b\r")));  // consumed
    CHECK(alt_enter_state.content == "ab");   // neither a newline nor the raw bytes

    PromptEditorState ctrl_n_state;
    ctrl_n_state.content = "ab";
    ctrl_n_state.cursor_position = 1;
    auto ctrl_n_editor = MakeTestPromptEditor(TestTheme(), ctrl_n_state, {}, {}, {}, nullptr, nullptr,
                                          nullptr, nullptr, only_ctrl_n);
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

TEST_CASE("PromptEditor: a draft wraps at the main column's width, not the terminal's",
          "[prompt_editor][side]") {
    // A side view docked beside the editor narrows it: wrapped at the
    // terminal's width, the row ran under the frame's right edge.
    class ColumnsUi final : public minimal::client::plugins::HostUi {
    public:
        int columns = 0;
        void RequestRedraw() override {}
        void ShowView(const std::string&) override {}
        void CloseView(const std::string&) override {}
        void SetPanelVisible(const std::string&, bool) override {}
        void FocusPanel(const std::string&) override {}
        std::vector<minimal::client::plugins::KeyBindingInfo> KeyBindings() const override {
            return {};
        }
        std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
            return {};
        }
        std::vector<std::string> ThemeNames() const override { return {}; }
        int MainColumns() const override { return columns; }
    } ui;
    ui.columns = 30;
    PromptEditorState state;
    state.content = std::string(60, 'x');
    state.cursor_position = 0;
    auto& host = minimal_test::NewFakeEditorHost();
    auto editor = minimal::client::prompt_editor::MakePromptEditor(TestTheme(), state, host,
                                                                   nullptr, &ui);

    // A screen wider than the main column: the wrap comes from the seam,
    // not from the room the element is given.
    const std::string rendered = ToText(editor, 120, 10);
    std::size_t widest = 0;
    int x_rows = 0;
    for (std::size_t pos = 0; pos < rendered.size();) {
        const std::size_t newline = rendered.find('\n', pos);
        const std::string line = rendered.substr(pos, newline - pos);
        const auto xs = static_cast<std::size_t>(std::count(line.begin(), line.end(), 'x'));
        if (xs > 0) ++x_rows;
        widest = std::max(widest, xs);
        if (newline == std::string::npos) break;
        pos = newline + 1;
    }
    // 30 columns less the gutter and the caret's cell: 27 per row, 3 rows.
    CHECK(widest == 27);
    CHECK(x_rows == 3);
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

TEST_CASE("PromptEditor: control bytes and key sequences inside a paste run no key",
          "[prompt_editor][paste]") {
    // A paste is content: a 0x15 byte in it is not ctrl+u (which erased the
    // draft), ESC [ A is not a history recall, and neither is typed as text.
    minimal::client::PromptHistory hist;
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, [](const std::string&) {}, {}, {},
                                       nullptr, nullptr, nullptr, &hist);
    TypeInto(editor, "recalled line");
    REQUIRE(editor->OnEvent(ftxui::Event::Return));
    REQUIRE(hist.Entries() == std::vector<std::string>{"recalled line"});
    TypeInto(editor, "draft ");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    editor->OnEvent(ftxui::Event::Character(std::string(1, '\x15')));   // ctrl+u
    editor->OnEvent(ftxui::Event::Character(std::string(1, '\x01')));   // ctrl+a
    editor->OnEvent(ftxui::Event::Character(std::string(1, '\x0B')));   // ctrl+k
    editor->OnEvent(ftxui::Event::ArrowUp);
    editor->OnEvent(ftxui::Event::Escape);
    editor->OnEvent(ftxui::Event::Backspace);
    // One event of several code points: a control byte anywhere in it
    // keeps all of it out.
    editor->OnEvent(ftxui::Event::Character(std::string("a\x15" "b")));
    TypeInto(editor, "kept");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    CHECK(state.content == "draft kept");
    CHECK(state.cursor_position == static_cast<int>(state.content.size()));
}

TEST_CASE("PromptEditor: a command line before the catalog arrives drops a mention query",
          "[prompt_editor][suggest]") {
    // No catalog yet (Commands() is null): the '/' line skips the mention
    // path, so the query armed for "@sr" must not land over the command.
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, {}, {}, [](const std::string&) {
            return std::optional<std::vector<std::string>>(std::vector<std::string>{"src/"});
        });
    state.content = "@sr";
    state.cursor_position = 3;
    ToText(editor, 40, 6);
    REQUIRE(state.query_pending);

    state.content = "/se";
    state.cursor_position = 3;
    state.query_at = std::chrono::steady_clock::now() - std::chrono::seconds(1);   // debounce over
    ToText(editor, 40, 6);
    CHECK_FALSE(state.list_open);
    CHECK(state.suggestions.empty());
    CHECK(state.completions.empty());
    CHECK_FALSE(state.query_pending);
    CHECK_FALSE(state.query_pending_hint.load());
}

TEST_CASE("PromptEditor: an accepted file mention leaves Enter to send",
          "[prompt_editor][suggest]") {
    std::vector<std::string> sent;
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, [&](const std::string& text) { sent.push_back(text); }, {},
        [](const std::string&) {
            return std::optional<std::vector<std::string>>(std::vector<std::string>{"src/a.cpp"});
        });
    const auto answer_now = [&] {
        ToText(editor, 40, 6);   // arms the query for the token at the cursor
        state.query_at = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        ToText(editor, 40, 6);   // the answer lands
    };
    TypeInto(editor, "see @sr");
    answer_now();
    REQUIRE(state.list_open);
    REQUIRE(editor->OnEvent(ftxui::Event::Tab));
    REQUIRE(state.content == "see @src/a.cpp");
    answer_now();   // "src/a.cpp" answers itself
    CHECK_FALSE(state.list_open);
    REQUIRE(editor->OnEvent(ftxui::Event::Return));
    CHECK(sent == std::vector<std::string>{"see @src/a.cpp"});
}

TEST_CASE("PromptEditor: a paste cut off by a modal is still one undo step",
          "[prompt_editor][undo][paste]") {
    // The end marker never reached the editor: OnFocusLost cleared the flag.
    // The paste so far is recorded at the next event.
    PromptEditorState state;
    auto pasting = std::make_shared<bool>(false);
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr,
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
        TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr, nullptr,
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

TEST_CASE("PromptEditor: prompt.newline rebound to a printable key is content mid-paste",
          "[prompt_editor][paste]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(
        TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr, nullptr,
        [](std::string_view action, const ftxui::Event& event) {
            return action == "prompt.newline" && event == ftxui::Event::Character("~");
        });
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    TypeInto(editor, "a~b");
    REQUIRE(editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    CHECK(state.content == "a~b");
    REQUIRE(editor->OnEvent(ftxui::Event::Character("~")));   // typed: the action
    CHECK(state.content == "a~b\n");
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

TEST_CASE("PromptUndo: the history is capped in bytes, not only in steps",
          "[prompt_editor][undo]") {
    using minimal::client::prompt_editor::kMaxUndoBytes;
    PromptUndo undo;
    const auto now = std::chrono::steady_clock::now();
    // Each step a quarter of the budget plus one: four would overflow it.
    const std::size_t step_bytes = kMaxUndoBytes / 4 + 1;
    for (char c = 'a'; c < 'a' + 8; ++c) {
        undo.Record({std::string(step_bytes, c), 0}, PromptUndo::Kind::Other, 0, false, now);
    }
    CHECK(undo.undo_depth() == 3);
    CHECK(undo.bytes() <= kMaxUndoBytes);
    // The oldest went first: the newest three steps are what undo reaches.
    auto step = undo.Undo({"current", 0});
    REQUIRE(step.has_value());
    CHECK(step->content.front() == 'h');
    // The redo side counts too, and a snapshot larger than the whole budget
    // is still kept as the one step that undoes it.
    undo.Record({std::string(kMaxUndoBytes + 1, 'z'), 0}, PromptUndo::Kind::Other, 0, false,
                now);
    CHECK(undo.redo_depth() == 0);
    CHECK(undo.undo_depth() == 1);
    REQUIRE(undo.Undo({"current", 0}).has_value());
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
        nullptr, nullptr, &hist);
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
        nullptr, nullptr, &hist);
    const auto submit = [&](const std::string& line) {
        state.content = line;
        state.cursor_position = static_cast<int>(line.size());
        REQUIRE(editor->OnEvent(ftxui::Event::Return));
    };

    submit("/secret set openai sk-live-789");
    submit("/new now");
    CHECK(hist.Entries() == std::vector<std::string>{"/secret", "/new now"});
}

TEST_CASE("PromptEditor instance: SetText is one undo step and drops the old redo",
          "[prompt_editor][undo]") {
    auto& host = minimal_test::NewFakeEditorHost();
    auto editor = minimal::client::prompt_editor::Factory().Make(host, TestTheme());
    auto component = editor->component();
    editor->SetText("first");
    TypeInto(component, "x");
    REQUIRE(editor->Text() == "firstx");
    REQUIRE(component->OnEvent(Key("alt+z")));
    REQUIRE(editor->Text() == "first");   // "firstx" is now the redo

    // A replacement from outside is an edit: the old draft's redo is gone,
    // and undo brings that draft back.
    editor->SetText("second");
    CHECK(component->OnEvent(Key("ctrl+alt+z")));
    CHECK(editor->Text() == "second");
    CHECK(component->OnEvent(Key("alt+z")));
    CHECK(editor->Text() == "first");
}

TEST_CASE("PromptEditor instance: mid-paste the editor claims every key ahead of bindings",
          "[prompt_editor][claims][paste]") {
    auto& host = minimal_test::NewFakeEditorHost();
    auto editor = minimal::client::prompt_editor::Factory().Make(host, TestTheme());
    auto component = editor->component();
    CHECK_FALSE(editor->Claims(Key("ctrl+o")));
    REQUIRE(component->OnEvent(ftxui::Event::Special("\x1b[200~")));
    CHECK(editor->Claims(Key("ctrl+o")));
    CHECK(editor->Claims(ftxui::Event::Character("a")));
    REQUIRE(component->OnEvent(ftxui::Event::Special("\x1b[201~")));
    CHECK_FALSE(editor->Claims(Key("ctrl+o")));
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
    for (const auto& key : {ftxui::Event::Escape, ftxui::Event::Tab, ftxui::Event::Return,
                            ftxui::Event::ArrowUp, ftxui::Event::ArrowDown}) {
        CHECK_FALSE(editor->Claims(key));
    }

    editor->SetText("/pa");
    CHECK(editor->Text() == "/pa");
    component->Render();   // the list opens from the render pass
    for (const auto& key : {ftxui::Event::Escape, ftxui::Event::Tab, ftxui::Event::Return,
                            ftxui::Event::ArrowUp, ftxui::Event::ArrowDown}) {
        CHECK(editor->Claims(key));
    }
    CHECK_FALSE(editor->Claims(ftxui::Event::Character("x")));
    CHECK_FALSE(editor->Claims(ftxui::Event::ArrowLeft));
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
                                       nullptr, nullptr, &history);
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "a\nb");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "old");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content == "a\nb");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content.empty());   // back to the draft
}

// --- Word editing (prompt_editor.hpp's WORD EDITING) -------------------------

using minimal::client::prompt_editor::NextWordEnd;
using minimal::client::prompt_editor::PreviousWordStart;

TEST_CASE("Word boundaries: alphanumeric runs, split by punctuation and lines",
          "[prompt_editor][word]") {
    const std::string text = "foo.bar  baz_qux\nnext-line";
    // Backward: past separators, then to the word's start.
    CHECK(PreviousWordStart(text, text.size()) == 22);    // "line"
    CHECK(PreviousWordStart(text, 22) == 17);              // "next" (past '-')
    CHECK(PreviousWordStart(text, 17) == 13);              // "qux", across the newline
    CHECK(PreviousWordStart(text, 13) == 9);               // "baz" (past '_')
    CHECK(PreviousWordStart(text, 9) == 4);                // "bar", past both spaces
    CHECK(PreviousWordStart(text, 4) == 0);                // "foo" (past '.')
    CHECK(PreviousWordStart(text, 0) == 0);
    CHECK(PreviousWordStart(text, 2) == 0);                // mid-word: its start
    // Forward: past separators, then to the word's end.
    CHECK(NextWordEnd(text, 0) == 3);
    CHECK(NextWordEnd(text, 3) == 7);
    CHECK(NextWordEnd(text, 7) == 12);
    CHECK(NextWordEnd(text, 12) == 16);
    CHECK(NextWordEnd(text, 16) == 21);                    // across the newline
    CHECK(NextWordEnd(text, 21) == text.size());
    CHECK(NextWordEnd(text, text.size()) == text.size());
    CHECK(NextWordEnd(text, 1) == 3);                      // mid-word: its end
    // Out of range clamps; separators only: the edge.
    CHECK(PreviousWordStart(text, text.size() + 5) == 22);
    CHECK(NextWordEnd("  ..  ", 0) == 6);
    CHECK(PreviousWordStart("  ..  ", 6) == 0);
}

TEST_CASE("Word boundaries: non-ASCII letters are word characters", "[prompt_editor][word]") {
    const std::string text = "naïve café";   // ï and é are two bytes each
    CHECK(PreviousWordStart(text, text.size()) == 7);
    CHECK(NextWordEnd(text, 0) == 6);
    CHECK(PreviousWordStart(text, 6) == 0);
}

TEST_CASE("PromptEditor: word motion on every encoding", "[prompt_editor][word]") {
    struct Case {
        const char* name;
        ftxui::Event left;
        ftxui::Event right;
    };
    const Case cases[] = {
        {"ESC b / ESC f (macOS Option+arrow, readline)", ftxui::Event::Special("\x1b" "b"),
         ftxui::Event::Special("\x1b" "f")},
        {"CSI 1;3 (alt+arrow)", ftxui::Event::Special("\x1b[1;3D"),
         ftxui::Event::Special("\x1b[1;3C")},
        {"CSI 1;5 (ctrl+arrow)", ftxui::Event::Special("\x1b[1;5D"),
         ftxui::Event::Special("\x1b[1;5C")},
    };
    for (const auto& c : cases) {
        INFO(c.name);
        PromptEditorState state;
        state.content = "one two\nthree";
        state.cursor_position = static_cast<int>(state.content.size());
        auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
        CHECK(editor->OnEvent(c.left));
        CHECK(state.cursor_position == 8);    // "three"
        CHECK(editor->OnEvent(c.left));
        CHECK(state.cursor_position == 4);    // "two", across the line break
        CHECK(editor->OnEvent(c.right));
        CHECK(state.cursor_position == 7);    // end of "two"
        CHECK(editor->OnEvent(c.right));
        CHECK(state.cursor_position == 13);   // end of "three"
        CHECK(state.content == "one two\nthree");   // motion edits nothing
    }
}

TEST_CASE("PromptEditor: delete word backward and forward", "[prompt_editor][word]") {
    const ftxui::Event backward[] = {
        ftxui::Event::Special("\x1b\x7f"), ftxui::Event::Special("\x1b\x08"),
        ftxui::Event::Special("\x1b[127;3u"), ftxui::Event::Special("\x1b[27;3;127~"),
        ftxui::Event::Special("\x1b[127;5u"),   // ctrl+backspace (kitty)
    };
    for (const auto& key : backward) {
        PromptEditorState state;
        state.content = "git commit --amend\nnext";
        state.cursor_position = 19;   // start of "next"
        auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
        CHECK(editor->OnEvent(key));
        CHECK(state.content == "git commit --next");   // "amend\n" gone
        CHECK(state.cursor_position == 13);
        CHECK(editor->OnEvent(key));
        CHECK(state.content == "git next");             // "commit --" gone
        CHECK(state.cursor_position == 4);
    }

    PromptEditorState state;
    state.content = "git commit --amend\nnext";
    state.cursor_position = 3;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    CHECK(editor->OnEvent(ftxui::Event::Special("\x1b" "d")));
    CHECK(state.content == "git --amend\nnext");
    CHECK(state.cursor_position == 3);
    CHECK(editor->OnEvent(ftxui::Event::Special("\x1b" "d")));
    CHECK(editor->OnEvent(ftxui::Event::Special("\x1b" "d")));   // across the line break
    CHECK(state.content == "git");
    CHECK(editor->OnEvent(ftxui::Event::Special("\x1b" "d")));   // at the end: consumed, no-op
    CHECK(state.content == "git");
}

TEST_CASE("PromptEditor: a word delete is one undo step of its own", "[prompt_editor][word][undo]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "keep drop");
    REQUIRE(editor->OnEvent(Key("alt+backspace")));
    REQUIRE(state.content == "keep ");
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "keep drop");
    CHECK(state.cursor_position == 9);
}

TEST_CASE("PromptEditor: a no-op word delete leaves the open undo run alone",
          "[prompt_editor][word][undo][regression]") {
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
    TypeInto(editor, "ab");
    REQUIRE(editor->OnEvent(Key("alt+d")));   // at the end: nothing to delete
    REQUIRE(state.content == "ab");
    TypeInto(editor, "c");
    REQUIRE(editor->OnEvent(Key("alt+z")));
    CHECK(state.content.empty());   // one typing step, not "ab" then "c"
}

TEST_CASE("PromptEditor: a declared action bound onto a word alias's key wins",
          "[prompt_editor][word][keybindings][regression]") {
    // Review: the fixed aliases were asked before prompt.clear and
    // prompt.newline, so binding either to ctrl+left made it unreachable.
    const auto bound = [](std::string_view action, const ftxui::Event& event) {
        if (action == "prompt.clear") return event == Key("ctrl+left");
        if (action == "prompt.newline") return event == Key("ctrl+right");
        return minimal_test::DefaultEditorKeyMatches(action, event);
    };
    PromptEditorState state;
    state.content = "ab cd";
    state.cursor_position = 5;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr,
                                       nullptr, bound);
    REQUIRE(editor->OnEvent(Key("ctrl+right")));
    CHECK(state.content == "ab cd\n");
    REQUIRE(editor->OnEvent(Key("ctrl+left")));
    CHECK(state.content.empty());
    // The other aliases still move by words.
    state.content = "ab cd";
    state.cursor_position = 5;
    REQUIRE(editor->OnEvent(Key("alt+left")));
    CHECK(state.cursor_position == 3);
}

TEST_CASE("PromptEditor: word keys follow key_matches and are content mid-paste",
          "[prompt_editor][word][paste]") {
    // Rebound: prompt.word_left on ctrl+alt+g; alt+b is then plain unbound
    // (the default no longer applies) -- the arrow aliases stay.
    const auto rebound = [](std::string_view action, const ftxui::Event& event) {
        return action == "prompt.word_left" && event == Key("ctrl+alt+g");
    };
    PromptEditorState state;
    state.content = "ab cd";
    state.cursor_position = 5;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr,
                                       nullptr, rebound);
    REQUIRE(editor->OnEvent(Key("ctrl+alt+g")));
    CHECK(state.cursor_position == 3);
    REQUIRE(editor->OnEvent(Key("ctrl+left")));
    CHECK(state.cursor_position == 0);

    // Mid-paste a macOS Option glyph is text, never a word key.
    auto pasting = std::make_shared<bool>(false);
    PromptEditorState pasted;
    auto paste_editor =
        MakeTestPromptEditor(TestTheme(), pasted, {}, {}, {}, nullptr, nullptr, pasting);
    REQUIRE(paste_editor->OnEvent(ftxui::Event::Special("\x1b[200~")));
    paste_editor->OnEvent(ftxui::Event::Character("x"));
    paste_editor->OnEvent(ftxui::Event::Character("∫"));
    REQUIRE(paste_editor->OnEvent(ftxui::Event::Special("\x1b[201~")));
    CHECK(pasted.content == "x∫");
}

TEST_CASE("The default global keymap claims none of the editor's editing keys",
          "[prompt_editor][word][keybindings]") {
    // Global actions dispatch BEFORE the editor: a default bound to one of
    // these keys makes it dead in the prompt (alt+b was turn.background).
    // Every encoding of every key counts -- alt+left's CSI 1;3D is the same
    // press as macOS Option+left's ESC b only in the user's hand.
    std::vector<std::string> editor_keys;
    for (const auto& action : minimal::client::prompt_editor::Factory().Actions()) {
        editor_keys.push_back(action.default_key);
    }
    for (const auto& alias : minimal::client::prompt_editor::WordEditAliases()) {
        editor_keys.emplace_back(alias.spec);
    }
    REQUIRE(std::find(editor_keys.begin(), editor_keys.end(), "alt+b") != editor_keys.end());
    // The readline line keys are declared actions too.
    REQUIRE(std::find(editor_keys.begin(), editor_keys.end(), "ctrl+u") != editor_keys.end());

    const auto defaults =
        minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    const auto keymap = minimal::client::ResolvedKeymap::Build(defaults);
    for (const auto& spec : editor_keys) {
        const auto events = minimal::client::ParseKeySpec(spec);
        INFO("editor key: " << spec);
        REQUIRE_FALSE(events.empty());
        for (const auto& event : events) {
            for (const auto& [action, key] : defaults.all()) {
                INFO("global action: " << action << " (" << key << ")");
                CHECK_FALSE(keymap.Matches(action, event));
            }
        }
    }
}

// --- History browsing and the suggestion list (keybindings review) ----------

namespace {

std::shared_ptr<const std::vector<minimal::client::CommandCatalogEntry>> Commands(
    std::initializer_list<const char*> names) {
    std::vector<minimal::client::CommandCatalogEntry> entries;
    for (const char* name : names) entries.push_back({name, "a command", true, false});
    return std::make_shared<const std::vector<minimal::client::CommandCatalogEntry>>(
        std::move(entries));
}

}  // namespace

TEST_CASE("PromptEditor: every edit of a recalled line ends browsing",
          "[prompt_editor][history]") {
    // Only typed characters, Backspace and Delete used to reset the browse
    // position: after a newline, a kill, a word delete or a paste, Down
    // swapped the edited line for the draft and the edit was gone.
    const std::vector<std::pair<const char*, std::vector<ftxui::Event>>> edits{
        {"alt+enter (newline)", {Key("alt+enter")}},
        {"ctrl+u (kill)", {ftxui::Event::Character(std::string(1, '\x15'))}},
        {"ctrl+k (kill)", {ftxui::Event::Character(std::string(1, '\x0B'))}},
        {"alt+backspace (word)", {Key("alt+backspace")}},
        {"a paste", {ftxui::Event::Special("\x1b[200~"), ftxui::Event::Character("z"),
                     ftxui::Event::Special("\x1b[201~")}},
    };
    for (const auto& [name, events] : edits) {
        INFO(name);
        minimal::client::PromptHistory history;
        history.Record("recalled line");
        PromptEditorState state;
        auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr, nullptr,
                                           nullptr, nullptr, &history);
        TypeInto(editor, "draft");
        REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
        REQUIRE(state.content == "recalled line");
        state.cursor_position = 8;   // mid-line, so a kill takes something
        for (const auto& event : events) editor->OnEvent(event);
        const std::string edited = state.content;
        REQUIRE(edited != "recalled line");
        CHECK_FALSE(state.history_cursor.has_value());
        editor->OnEvent(ftxui::Event::ArrowDown);
        CHECK(state.content == edited);   // not the draft
    }
}

TEST_CASE("PromptEditor: an accepted completion ends browsing", "[prompt_editor][history]") {
    minimal::client::PromptHistory history;
    history.Record("/pa");
    const auto catalog = Commands({"pause"});
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr,
                                       [catalog] { return catalog; }, nullptr, nullptr, &history);
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(state.content == "/pa");
    editor->Render();   // the list opens from the render pass
    REQUIRE(state.list_open);
    REQUIRE(editor->OnEvent(ftxui::Event::Tab));
    CHECK(state.content == "/pause ");
    CHECK_FALSE(state.history_cursor.has_value());
}

TEST_CASE("PromptEditor: Up and Down on an empty history change nothing",
          "[prompt_editor][history]") {
    minimal::client::PromptHistory history;
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, &history);
    TypeInto(editor, "draft");
    editor->OnEvent(ftxui::Event::ArrowUp);
    editor->OnEvent(ftxui::Event::ArrowDown);
    CHECK(state.content == "draft");
    CHECK_FALSE(state.history_cursor.has_value());
}

TEST_CASE("PromptEditor: history walks past a recalled /-line with renders between",
          "[prompt_editor][history]") {
    // A recalled '/'-leading line re-arms the command list on the next
    // render; while browsing, Up/Down must still walk the history.
    minimal::client::PromptHistory history;
    history.Record("first");
    history.Record("/pa");
    const auto catalog = Commands({"pause", "pane"});
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr,
                                       [catalog] { return catalog; }, nullptr, nullptr, &history);
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "/pa");
    editor->Render();
    REQUIRE(state.list_open);
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.content == "first");
    editor->Render();
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content == "/pa");
    editor->Render();
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.content.empty());   // the (empty) draft
}

TEST_CASE("PromptEditor: arrows in an open suggestion list wrap at both ends",
          "[prompt_editor][suggestions]") {
    const auto catalog = Commands({"pane", "pass", "pause"});
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr,
                                       [catalog] { return catalog; });
    TypeInto(editor, "/pa");
    editor->Render();
    REQUIRE(state.list_open);
    REQUIRE(state.suggestions.size() == 3);
    REQUIRE(state.suggestion_selected == 0);
    CHECK(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.suggestion_selected == 2);   // 0 -> last
    CHECK(editor->OnEvent(ftxui::Event::ArrowUp));
    CHECK(state.suggestion_selected == 1);
    CHECK(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(editor->OnEvent(ftxui::Event::ArrowDown));
    CHECK(state.suggestion_selected == 0);   // last -> 0
}

TEST_CASE("PromptEditor: each word action declares its fixed aliases",
          "[prompt_editor][word][keybindings]") {
    // What startup checks a global binding against (an older
    // keybindings.json's group.previous on alt+left shadowed word-left).
    std::map<std::string, std::vector<std::string>> fixed;
    for (const auto& action : minimal::client::prompt_editor::Factory().Actions()) {
        fixed[action.id] = action.fixed_keys;
    }
    CHECK(fixed.at("prompt.word_left") == std::vector<std::string>{"alt+left", "ctrl+left"});
    CHECK(fixed.at("prompt.word_right") == std::vector<std::string>{"alt+right", "ctrl+right"});
    CHECK(fixed.at("prompt.delete_word_left") == std::vector<std::string>{"ctrl+backspace"});
    CHECK(fixed.at("prompt.newline").empty());
}

TEST_CASE("PromptEditor: the readline line keys are declared actions that follow key_matches",
          "[prompt_editor][keybindings]") {
    // They were fixed keys: a global binding on one took it with no startup
    // warning, and they could not be moved or found in the keymap help.
    std::map<std::string, std::string> defaults;
    for (const auto& action : minimal::client::prompt_editor::Factory().Actions()) {
        defaults[action.id] = action.default_key;
    }
    CHECK(defaults.at("prompt.line_start") == "ctrl+a");
    CHECK(defaults.at("prompt.line_end") == "ctrl+e");
    CHECK(defaults.at("prompt.kill_to_start") == "ctrl+u");
    CHECK(defaults.at("prompt.kill_to_end") == "ctrl+k");

    // On their defaults: start, end, kill either side of the caret.
    {
        PromptEditorState state;
        auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {});
        TypeInto(editor, "one two");
        // The bytes a terminal sends (ctrl+a, ctrl+k), and the parser's
        // other encoding (ctrl+e, ctrl+u): both are the action's key.
        REQUIRE(editor->OnEvent(ftxui::Event::Character(std::string(1, '\x01'))));
        CHECK(state.cursor_position == 0);
        REQUIRE(editor->OnEvent(Key("ctrl+e")));
        CHECK(state.cursor_position == 7);
        state.cursor_position = 3;
        REQUIRE(editor->OnEvent(ftxui::Event::Character(std::string(1, '\x0B'))));
        CHECK(state.content == "one");
        REQUIRE(editor->OnEvent(Key("ctrl+u")));
        CHECK(state.content.empty());
    }

    // Rebound: the new key does it, the old default is ordinary input again.
    const auto rebound = [](std::string_view action, const ftxui::Event& event) {
        if (action == "prompt.kill_to_start") return event == Key("ctrl+alt+g");
        if (action == "prompt.line_start") return event == Key("alt+h");
        return false;
    };
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr,
                                       nullptr, rebound);
    TypeInto(editor, "before after");
    state.cursor_position = 7;
    REQUIRE(editor->OnEvent(Key("ctrl+alt+g")));
    CHECK(state.content == "after");
    CHECK(state.cursor_position == 0);
    state.cursor_position = 3;
    REQUIRE(editor->OnEvent(Key("alt+h")));
    CHECK(state.cursor_position == 0);
    // The byte a terminal sends for ctrl+u (Key() gives the parser's other
    // encoding): no longer a kill, and not typed into the prompt either.
    CHECK(editor->OnEvent(ftxui::Event::Character(std::string(1, '\x15'))));
    CHECK(state.content == "after");
    // Printable text beside a control byte in one event is not dropped.
    editor->OnEvent(ftxui::Event::Character("x\x15"));
    CHECK(state.content.find('x') != std::string::npos);
}

TEST_CASE("PromptEditor: a global binding on a readline line key is said at startup",
          "[prompt_editor][keybindings]") {
    // Startup registers each slot default with EnsureDefault and warns on
    // its clash: a keybindings.json that puts a global action on ctrl+a now
    // hears that the editor's line_start is shadowed.
    auto keys = minimal::client::Keybindings::Parse(R"({"session.picker": "ctrl+a"})");
    keys.ApplyDefaults();
    std::string clash;
    for (const auto& action : minimal::client::prompt_editor::Factory().Actions()) {
        if (action.id != "prompt.line_start") continue;
        REQUIRE(keys.EnsureDefault(action.id, action.default_key, &clash));
    }
    CHECK(clash == "session.picker");
}

TEST_CASE("PromptEditor: a declared action rebound onto ctrl+u wins over the kill's default",
          "[prompt_editor]") {
    const auto clear_on_ctrl_u = [](std::string_view action, const ftxui::Event& event) {
        return action == "prompt.clear" &&
               event == ftxui::Event::Character(std::string(1, '\x15'));
    };
    PromptEditorState state;
    state.content = "before after";
    state.cursor_position = 7;
    auto editor = MakeTestPromptEditor(TestTheme(), state, {}, {}, {}, nullptr, nullptr, nullptr,
                                       nullptr, clear_on_ctrl_u);
    REQUIRE(editor->OnEvent(ftxui::Event::Character(std::string(1, '\x15'))));
    CHECK(state.content.empty());   // the whole buffer, not only up to the caret
}

TEST_CASE("PromptEditor: undo takes back a history recall", "[prompt_editor][history][undo]") {
    minimal::client::PromptHistory history;
    history.Record("old");
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, &history);
    TypeInto(editor, "draft");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(state.content == "old");
    CHECK(editor->OnEvent(Key("alt+z")));
    CHECK(state.content == "draft");
    CHECK_FALSE(state.history_cursor.has_value());
}

TEST_CASE("PromptEditor: prompt.clear while browsing drops the draft too",
          "[prompt_editor][history]") {
    minimal::client::PromptHistory history;
    history.Record("old");
    PromptEditorState state;
    auto editor = MakeTestPromptEditor(TestTheme(), state, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, &history);
    TypeInto(editor, "draft");
    REQUIRE(editor->OnEvent(ftxui::Event::ArrowUp));
    REQUIRE(state.history_draft == "draft");
    REQUIRE(editor->OnEvent(Key("ctrl+alt+u")));
    CHECK(state.content.empty());
    CHECK_FALSE(state.history_cursor.has_value());
    CHECK(state.history_draft.empty());
}

TEST_CASE("Shipped defaults: every core editor and chat key parses and none collide",
          "[prompt_editor][keybindings][chat_surface]") {
    // ctrl+alt+j (chat.scroll_down) once sent ESC LF, one of alt+enter's
    // encodings: an Alt+Enter scrolled the chat. Compared by encoded bytes
    // (KeysCollide), not by spelling.
    std::vector<std::pair<std::string, std::string>> all;   // (action, key)
    const auto core = minimal::client::Keybindings::Load("/nonexistent/minimal-default-keys");
    for (const auto& [action, key] : core.all()) all.emplace_back(action, key);
    for (const auto& action : minimal::client::prompt_editor::Factory().Actions()) {
        all.emplace_back(action.id, action.default_key);
    }
    minimal::client::chat_view::Surface surface({}, nullptr);
    for (const auto& action : surface.Actions()) all.emplace_back(action.id, action.default_key);

    for (std::size_t i = 0; i < all.size(); ++i) {
        INFO(all[i].first << " = " << all[i].second);
        CHECK_FALSE(minimal::client::ParseKeySpec(all[i].second).empty());
        for (std::size_t j = i + 1; j < all.size(); ++j) {
            INFO("vs " << all[j].first << " = " << all[j].second);
            CHECK_FALSE(minimal::client::KeysCollide(all[i].second, all[j].second));
        }
    }
}
