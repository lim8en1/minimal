#include "prompt_editor.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>

#include "policy.hpp"
#include "prompt_wrap.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/utf8.hpp"

namespace minimal::client::prompt_editor {

namespace {

using ftxui::Element;
using ftxui::Event;

// The prompt's own gutter: "❯ " on the first line, two spaces under it. The
// wrap width and the click-to-position mapping both account for it.
constexpr int kPromptGutter = 2;  // NOLINT(readability-magic-numbers): the columns of "❯ "
// The cell the caret takes past a row's last glyph. Rows wrap one column
// short of the width so it always fits: a row exactly as wide as the space
// left its caret -- and the terminal cursor -- one cell past the right edge.
constexpr int kCaretCell = 1;  // NOLINT(readability-magic-numbers): one cell, a fact

constexpr const char* kPromptPlaceholder =
    "type here; @ for files, / for commands, alt+enter for newline";

// Newline AT THE CURSOR, not appended to the end: appending always broke a
// newline inserted while editing mid-line (the common case -- Alt+Enter is
// how a multi-line prompt gets built up one line at a time) into a line
// dropped at the tail instead. cursor_position is clamped defensively --
// FTXUI only clamps it INTO content's bounds after an external splice, it
// never derives it, so a stale value from before some other edit must not be
// trusted past content's own length.
void InsertNewlineAtCursor(PromptEditorState& state) {
    const auto pos = std::clamp<std::size_t>(
        static_cast<std::size_t>(state.cursor_position), 0, state.content.size());
    state.content.insert(pos, "\n");
    state.cursor_position = static_cast<int>(pos) + 1;
}

// A word byte: an ASCII letter or digit, or any byte of a non-ASCII UTF-8
// sequence -- accented letters and non-Latin scripts are words, and a run
// boundary then never falls inside a code point.
bool IsWordByte(unsigned char c) {
    constexpr unsigned char kFirstNonAscii = 0x80;  // NOLINT(readability-magic-numbers): UTF-8's lead bit
    return c >= kFirstNonAscii || std::isalnum(c) != 0;
}

// Applies a word edit at the caret. Motion only moves the caret; a delete
// takes the same span out of the text, so UndoableEditor records it as one
// step of its own (like a kill line).
// Whether the word delete `edit` would remove anything: at the buffer's edge
// it removes nothing, and must not end the undo run either.
bool WordDeleteRemoves(const PromptEditorState& state, WordEdit edit) {
    const auto pos = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::max(state.cursor_position, 0)), 0, state.content.size());
    if (edit == WordEdit::DeleteLeft) return PreviousWordStart(state.content, pos) != pos;
    if (edit == WordEdit::DeleteRight) return NextWordEnd(state.content, pos) != pos;
    return false;
}

void ApplyWordEdit(PromptEditorState& state, WordEdit edit) {
    const auto pos = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::max(state.cursor_position, 0)), 0, state.content.size());
    switch (edit) {
        case WordEdit::Left:
            state.cursor_position = static_cast<int>(PreviousWordStart(state.content, pos));
            break;
        case WordEdit::Right:
            state.cursor_position = static_cast<int>(NextWordEnd(state.content, pos));
            break;
        case WordEdit::DeleteLeft: {
            const std::size_t from = PreviousWordStart(state.content, pos);
            state.content.erase(from, pos - from);
            state.cursor_position = static_cast<int>(from);
            break;
        }
        case WordEdit::DeleteRight:
            state.content.erase(pos, NextWordEnd(state.content, pos) - pos);
            state.cursor_position = static_cast<int>(pos);
            break;
    }
}

// Render-pass geometry shared with the mouse handler below: where the wrapped
// rows landed on screen and which content slice they show. Written by the
// Renderer every frame (its vbox is reflected into `box`), read on mouse
// events -- the wrapped Input's own click-to-position is out of the loop now
// that its Render() output is no longer what the frame draws.
struct PromptMouseMap {
    ftxui::Box box;
    std::size_t first_row = 0;
    PromptWrapResult wrap;
};

// The start index of the '@' token the CURSOR currently sits inside (or at
// the end of), or nullopt if none. Scans backward from `cursor`: an '@' hit
// before any whitespace means the cursor is inside a live mention token;
// whitespace hit first (or the buffer start reached with neither) means it
// isn't. Anchored at the cursor, not `text.rfind('@')` over the WHOLE
// buffer -- editing an EARLIER '@' with the cursor placed back inside it
// used to resolve to whichever '@' was LAST in the buffer, regardless of
// where the cursor actually was.
std::optional<std::size_t> MentionTokenStart(const std::string& text, int cursor) {
    const std::size_t pos = std::clamp<std::size_t>(
        cursor < 0 ? std::size_t{0} : static_cast<std::size_t>(cursor), std::size_t{0},
        text.size());
    std::size_t i = pos;
    while (i > 0) {
        const char c = text[i - 1];
        if (c == '@') return i - 1;
        if (std::isspace(static_cast<unsigned char>(c))) return std::nullopt;
        --i;
    }
    return std::nullopt;
}

// Where the token starting at `at` (an '@') ends: the next whitespace, or
// the end of the buffer. Only accept_suggestion needs this -- MentionPrefixAt
// (below) only ever needs up TO the cursor, not the whole token.
std::size_t MentionTokenEnd(const std::string& text, std::size_t at) {
    std::size_t i = at + 1;
    while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    return i;
}

// The token being completed: the text between the '@' MentionTokenStart
// found and the cursor -- what the user has typed SO FAR, which is what
// narrows the suggestion list. Bash-completion shape: a mention is '@' +
// non-space characters.
std::string MentionPrefixAt(const std::string& text, int cursor) {
    const auto at = MentionTokenStart(text, cursor);
    if (!at.has_value()) return "";
    const std::size_t pos = std::clamp<std::size_t>(
        cursor < 0 ? std::size_t{0} : static_cast<std::size_t>(cursor), std::size_t{0},
        text.size());
    return text.substr(*at + 1, pos - *at - 1);
}

// True while `text` is STILL a command name being typed: '/' plus zero or
// more non-space characters, and nothing else. Once whitespace lands the
// command is chosen and editing its arguments is nobody's autocomplete
// business. "Zero" is deliberate -- a bare "/" is the START of typing a
// command name, not a finished non-command line -- see CommandPrefixOf below,
// which used to conflate that with "not a command line at all" (both
// returned "").
bool IsCommandNameInProgress(const std::string& text) {
    if (text.empty() || text.front() != '/') return false;
    for (std::size_t i = 1; i < text.size(); ++i) {
        if (std::isspace(static_cast<unsigned char>(text[i]))) return false;
    }
    return true;
}

// The command name typed so far, once IsCommandNameInProgress is true (an
// empty result then means "match every command", not "not a command line").
std::string CommandPrefixOf(const std::string& text) {
    if (text.empty() || text.front() != '/') return "";
    for (std::size_t i = 1; i < text.size(); ++i) {
        if (std::isspace(static_cast<unsigned char>(text[i]))) return "";
    }
    return text.substr(1);
}

// Undo/redo around the whole editor (PromptUndo). A ComponentBase subclass,
// not a CatchEvent: recording needs the text AFTER the editor's handlers and
// the Input have applied the event, and a CatchEvent runs before its child.
// Its one child stays registered, so focus resolves through it unchanged.
class UndoableEditor : public ftxui::ComponentBase {
public:
    UndoableEditor(ftxui::Component inner, PromptEditorState& state,
                   std::shared_ptr<bool> pasting,
                   std::function<bool(std::string_view, const Event&)> key_matches)
        : state_(state), pasting_(std::move(pasting)), key_matches_(std::move(key_matches)) {
        Add(std::move(inner));
    }

    bool OnEvent(Event event) override {
        // A paste that ended without its end marker reaching here (a modal
        // swallowed it; OnFocusLost cleared the flag) is recorded now.
        if (!*pasting_ && paste_before_) FinishPaste();
        // Mid-paste: ONE undo step for the whole paste, snapshotted when it
        // started. Copying and comparing the buffer on every pasted
        // character -- a bracketed paste is one event per character -- made
        // a paste quadratic: half a megabyte froze the UI for seconds.
        if (*pasting_) {
            const bool handled = ComponentBase::OnEvent(event);
            if (!*pasting_) FinishPaste();
            return handled;
        }

        // Not mid-paste: pasted bytes are content, whatever key they spell.
        if (!event.is_mouse()) {
            const bool undo = key_matches_("prompt.undo", event);
            if (undo || key_matches_("prompt.redo", event)) {
                PromptUndo::Snapshot current{state_.content, state_.cursor_position};
                auto target = undo ? state_.undo.Undo(std::move(current))
                                   : state_.undo.Redo(std::move(current));
                if (target) Restore(std::move(*target));
                return true;   // consumed even with nothing to undo: never typed as text
            }
        }

        // A mouse event moves the caret at most (no mouse path edits the
        // text): no whole-buffer snapshot for each one of a motion stream.
        if (event.is_mouse()) {
            const int cursor = state_.cursor_position;
            const bool handled = ComponentBase::OnEvent(event);
            if (state_.cursor_position != cursor) state_.undo.BreakRun();
            return handled;
        }

        PromptUndo::Snapshot before{state_.content, state_.cursor_position};
        const std::optional<std::uint64_t> browse_before = state_.history_cursor;
        const std::uint64_t generation = state_.undo.generation();
        const bool handled = ComponentBase::OnEvent(event);
        // Submitted: the stacks were cleared, and the line is gone for good.
        if (state_.undo.generation() != generation) return handled;
        // A new paste never merges into the previous one, and is recorded
        // whole when it ends (above).
        if (*pasting_) {
            state_.undo.BreakRun();
            paste_before_ = std::move(before);
            return handled;
        }
        if (state_.content == before.content) {
            if (state_.cursor_position != before.cursor) state_.undo.BreakRun();
            return handled;
        }
        // The text changed and the browse position did not move: an edit of
        // a recalled line (a newline, a kill, a word delete, an accepted
        // completion -- any path), so it is no longer history[cursor] and a
        // later Up/Down must not discard it. A recall moves the position.
        if (state_.history_cursor.has_value() && state_.history_cursor == browse_before) {
            state_.history_cursor.reset();
        }
        const PromptUndo::Kind kind = KindOf(event, before.content.size());
        const bool breaks_run =
            kind == PromptUndo::Kind::Insert &&
            std::isspace(static_cast<unsigned char>(event.character().front()));
        state_.undo.Record(std::move(before), kind, state_.cursor_position, breaks_run,
                           std::chrono::steady_clock::now());
        return handled;
    }

private:
    PromptUndo::Kind KindOf(const Event& event, std::size_t size_before) const {
        if (*pasting_) return PromptUndo::Kind::Paste;
        if (event == Event::Backspace || event == Event::Delete) return PromptUndo::Kind::Erase;
        // A typed printable character (the ctrl+letter bytes are "characters"
        // to FTXUI too, and kill-line is its own step).
        if (event.is_character() && !event.character().empty() &&
            state_.content.size() > size_before) {
            const auto first = static_cast<unsigned char>(event.character().front());
            if (!std::iscntrl(first)) return PromptUndo::Kind::Insert;
        }
        return PromptUndo::Kind::Other;
    }

    void FinishPaste() {
        PromptUndo::Snapshot before = std::move(*paste_before_);
        paste_before_.reset();
        if (state_.content == before.content) return;
        state_.history_cursor.reset();   // pasted into: no longer the recalled line
        state_.undo.Record(std::move(before), PromptUndo::Kind::Paste, state_.cursor_position,
                           /*breaks_run=*/false, std::chrono::steady_clock::now());
        state_.undo.BreakRun();   // typing after a paste is its own step
    }

    void Restore(PromptUndo::Snapshot snapshot) {
        state_.content = std::move(snapshot.content);
        state_.cursor_position =
            std::clamp(snapshot.cursor, 0, static_cast<int>(state_.content.size()));
        // The restored text is no longer the recalled history line.
        state_.history_cursor.reset();
    }

    PromptEditorState& state_;
    std::shared_ptr<bool> pasting_;
    // The text as the current paste found it (set at its start marker).
    std::optional<PromptUndo::Snapshot> paste_before_;
    std::function<bool(std::string_view, const Event&)> key_matches_;
};

}  // namespace

const std::vector<WordEditAlias>& WordEditAliases() {
    static const std::vector<WordEditAlias> aliases{
        {"alt+left", WordEdit::Left},          {"ctrl+left", WordEdit::Left},
        {"alt+right", WordEdit::Right},        {"ctrl+right", WordEdit::Right},
        {"ctrl+backspace", WordEdit::DeleteLeft},
    };
    return aliases;
}

std::size_t PreviousWordStart(std::string_view text, std::size_t pos) {
    pos = std::min(pos, text.size());
    while (pos > 0 && !IsWordByte(static_cast<unsigned char>(text[pos - 1]))) --pos;
    while (pos > 0 && IsWordByte(static_cast<unsigned char>(text[pos - 1]))) --pos;
    return pos;
}

std::size_t NextWordEnd(std::string_view text, std::size_t pos) {
    pos = std::min(pos, text.size());
    while (pos < text.size() && !IsWordByte(static_cast<unsigned char>(text[pos]))) ++pos;
    while (pos < text.size() && IsWordByte(static_cast<unsigned char>(text[pos]))) ++pos;
    return pos;
}

void PromptUndo::Push(std::vector<Snapshot>& stack, Snapshot snapshot) {
    bytes_ += snapshot.content.size();
    stack.push_back(std::move(snapshot));
}

PromptUndo::Snapshot PromptUndo::Pop(std::vector<Snapshot>& stack) {
    Snapshot snapshot = std::move(stack.back());
    stack.pop_back();
    bytes_ -= snapshot.content.size();
    return snapshot;
}

void PromptUndo::TrimToBudget() {
    // Oldest first: undo_.front() is the step furthest back, redo_.front()
    // the redo furthest ahead.
    std::size_t undo_drop = 0;
    while (bytes_ > kMaxUndoBytes && undo_.size() - undo_drop + redo_.size() > 1 &&
           undo_drop < undo_.size()) {
        bytes_ -= undo_[undo_drop++].content.size();
    }
    undo_.erase(undo_.begin(), undo_.begin() + static_cast<std::ptrdiff_t>(undo_drop));
    std::size_t redo_drop = 0;
    while (bytes_ > kMaxUndoBytes && undo_.size() + redo_.size() - redo_drop > 1 &&
           redo_drop < redo_.size()) {
        bytes_ -= redo_[redo_drop++].content.size();
    }
    redo_.erase(redo_.begin(), redo_.begin() + static_cast<std::ptrdiff_t>(redo_drop));
}

void PromptUndo::Record(Snapshot before, Kind kind, int cursor_after, bool breaks_run,
                        std::chrono::steady_clock::time_point now) {
    for (const Snapshot& dropped : redo_) bytes_ -= dropped.content.size();
    redo_.clear();
    const bool coalesce =
        run_open_ && !breaks_run && kind != Kind::Other && kind == run_kind_ &&
        (kind == Kind::Paste || (before.cursor == run_cursor_ && now - run_at_ <= kUndoCoalesceGap));
    if (!coalesce) {
        Push(undo_, std::move(before));
        if (undo_.size() > kMaxUndoSteps) {
            bytes_ -= undo_.front().content.size();
            undo_.erase(undo_.begin());
        }
        TrimToBudget();
    }
    run_open_ = kind != Kind::Other;
    run_kind_ = kind;
    run_cursor_ = cursor_after;
    run_at_ = now;
}

std::optional<PromptUndo::Snapshot> PromptUndo::Undo(Snapshot current) {
    if (undo_.empty()) return std::nullopt;
    Snapshot target = Pop(undo_);
    Push(redo_, std::move(current));
    TrimToBudget();
    run_open_ = false;
    return target;
}

std::optional<PromptUndo::Snapshot> PromptUndo::Redo(Snapshot current) {
    if (redo_.empty()) return std::nullopt;
    Snapshot target = Pop(redo_);
    Push(undo_, std::move(current));
    TrimToBudget();
    run_open_ = false;
    return target;
}

void PromptUndo::Clear() {
    undo_.clear();
    redo_.clear();
    bytes_ = 0;
    run_open_ = false;
    ++generation_;
}

ftxui::Component MakePromptEditor(const Theme& theme, PromptEditorState& state,
                                  plugins::PromptEditorHost& host,
                                  std::shared_ptr<bool> pasting, const plugins::HostUi* ui) {
    using namespace ftxui;
    plugins::PromptEditorHost* const host_ptr = &host;
    const auto key_matches = [host_ptr](std::string_view action, const Event& event) {
        return host_ptr->Matches(action, event);
    };
    const std::function<bool(const Event&)> newline_check =
        [key_matches](const Event& event) { return key_matches("prompt.newline", event); };
    const std::function<bool(const Event&)> clear_check =
        [key_matches](const Event& event) { return key_matches("prompt.clear", event); };
    // The word edit `event` asks for by its declared action's key (whatever
    // the user bound).
    const std::function<std::optional<WordEdit>(const Event&)> word_action_of =
        [key_matches](const Event& event) -> std::optional<WordEdit> {
        static const std::vector<std::pair<std::string_view, WordEdit>> kActions{
            {kWordLeftAction, WordEdit::Left},
            {kWordRightAction, WordEdit::Right},
            {kDeleteWordLeftAction, WordEdit::DeleteLeft},
            {kDeleteWordRightAction, WordEdit::DeleteRight},
        };
        for (const auto& [action, edit] : kActions) {
            if (key_matches(action, event)) return edit;
        }
        return std::nullopt;
    };
    // ...or by one of the fixed aliases -- asked only after every declared
    // action (prompt.clear, prompt.newline too), so a key the user bound to
    // one of those is that action, never the alias it happens to share.
    const std::function<std::optional<WordEdit>(const Event&)> word_alias_of =
        [](const Event& event) -> std::optional<WordEdit> {
        static const std::vector<std::pair<std::vector<Event>, WordEdit>> kAliases = [] {
            std::vector<std::pair<std::vector<Event>, WordEdit>> out;
            for (const auto& alias : WordEditAliases()) {
                out.emplace_back(ParseKeySpec(std::string(alias.spec)), alias.edit);
            }
            return out;
        }();
        for (const auto& [events, edit] : kAliases) {
            if (std::find(events.begin(), events.end(), event) != events.end()) return edit;
        }
        return std::nullopt;
    };

    // Multiline ON: Return-as-newline is the Input's default, so the submit
    // decision is ours -- CatchEvent sees every event first. cursor_position
    // is bound explicitly (not the 2-arg factory) so accept_suggestion below
    // can move the caret after splicing in a completion -- FTXUI's own
    // InputOption otherwise owns that position privately, unreachable from
    // here, and only clamps it into range rather than moving it.
    InputOption input_option;
    input_option.content = &state.content;
    input_option.placeholder = kPromptPlaceholder;
    input_option.cursor_position = &state.cursor_position;
    auto input = Input(input_option);

    // Render/mouse shared geometry (see PromptMouseMap). One per editor,
    // captured by both the CatchEvent below and the Renderer at the end.
    auto mouse_map = std::make_shared<PromptMouseMap>();

    // Accept the highlighted suggestion in place. Shared by Tab and (when the
    // list is open) Enter -- see below for why Enter needed this at all.
    // Completions may differ from the displayed text (a command completes to
    // its name plus a space, not to the annotation line).
    const auto accept_suggestion = [&] {
        if (state.suggestion_selected < static_cast<int>(state.completions.size())) {
            const std::string& completion = state.completions[state.suggestion_selected];
            if (IsCommandNameInProgress(state.content)) {
                // A command line IS its prefix: whole-line replacement.
                state.content = completion;
                state.cursor_position = static_cast<int>(state.content.size());
            } else {
                // A mention SPLICES the path over the @token: whole-line
                // replacement destroyed the user's prose AND manufactured
                // a '/'-leading line the dispatcher would route as a
                // command. The '@' stays -- the server's expansion scans
                // for '@' + non-space tokens.
                //
                // The token replaced is the one AT THE CURSOR (MentionTokenStart),
                // not content.rfind('@') over the whole buffer -- the old
                // whole-buffer search always found the LAST '@' typed, so
                // completing a mention the cursor had been moved back INTO
                // (to fix an earlier one, say) spliced over -- and destroyed
                // -- every char after the cursor up to and past that later
                // '@', including whatever the user had typed after it. The
                // WHOLE token is replaced (MentionTokenEnd), not just up to
                // the cursor: completing mid-token ("@src|extra", cursor
                // between them) should not leave "extra" glued onto the
                // inserted path.
                if (const auto at = MentionTokenStart(state.content, state.cursor_position)) {
                    const std::size_t end = MentionTokenEnd(state.content, *at);
                    const std::string spliced = "@" + completion;
                    state.content =
                        state.content.substr(0, *at) + spliced + state.content.substr(end);
                    state.cursor_position = static_cast<int>(*at + spliced.size());
                    // The token is done: its own answer re-opened the list
                    // over it, and the next Enter completed again instead of
                    // sending. A directory ("src/") goes on to its contents.
                    if (completion.empty() || completion.back() != '/') {
                        state.list_dismissed_for = state.content;
                    }
                } else {
                    // No '@' relative to the cursor -- should not normally
                    // happen (MentionPrefixAt gated the query that produced
                    // this completion list), but degrade to appending rather
                    // than silently dropping a selected completion.
                    state.content += "@" + completion;
                    state.cursor_position = static_cast<int>(state.content.size());
                }
            }
        }
        state.list_open = false;
        state.suggestions.clear();
        state.completions.clear();
    };

    // Bracketed-paste mode (DECSET 2004) tracking -- see the handler's
    // comment. LIVES ON THE COMPONENT (a shared_ptr the handler owns a copy
    // of), not in PromptEditorState: it is input MODE, not per-tab content,
    // and the state is copied into snapshots. Caller-supplied so
    // HandleGlobalKey (keybinding_dispatch.cpp) can share it -- see the
    // `pasting` parameter's doc comment in the header. Null: a private flag.
    if (!pasting) pasting = std::make_shared<bool>(false);

    // accept_suggestion captured BY VALUE (a local closure object: `[&]`
    // would dangle the moment MakePromptEditor returns). `state` and the
    // host are by reference/pointer deliberately: both outlive the component
    // (the PromptEditor instance owns the state; core owns the host).
    auto with_events = CatchEvent(
        input, [&state, host_ptr, accept_suggestion, pasting, mouse_map, newline_check,
                clear_check, word_action_of, word_alias_of, key_matches](const Event& event) {
        // Bracketed paste (DECSET 2004): the terminal wraps a paste in
        // \x1b[200~ ... \x1b[201~ and every line break inside it arrives as
        // a plain Return, which used to submit each pasted line as its own
        // turn. FTXUI 7 delivers an unknown CSI sequence as Event::Special
        // with the raw bytes preserved (terminal_input_parser.cpp: ParseCSI's
        // default arm returns SPECIAL; Event::Special keeps input()), so the
        // markers are matchable here. While pasting, Return inserts a
        // newline (exactly as Alt+Enter does -- InsertNewlineAtCursor) and
        // the pasted characters pass through to the Input unchanged. A
        // terminal without 2004 support never delivers the markers and
        // behavior is exactly as it was before.
        if (event.input().find("\x1b[200~") != std::string::npos) {
            *pasting = true;
            return true;   // swallowed
        }
        if (event.input().find("\x1b[201~") != std::string::npos) {
            *pasting = false;
            return true;   // swallowed
        }
        // A pasted tab is content, not completion: Tab-accept below must not
        // replace the pasted text with whatever suggestion happened to show.
        if (*pasting && event == Event::Tab) {
            const auto at = static_cast<std::size_t>(
                std::clamp(state.cursor_position, 0, static_cast<int>(state.content.size())));
            state.content.insert(at, "\t");
            state.cursor_position = static_cast<int>(at) + 1;
            return true;
        }
        if (*pasting && event == Event::Return) {
            InsertNewlineAtCursor(state);
            return true;   // consumed
        }
        // Past those two, a pasted byte is printable content or nothing: a
        // control byte the paste carries (0x15 is ctrl+u's: it would erase
        // the draft) or an escape sequence (ESC [ A is the up arrow: a
        // history recall) must reach no key handler below, and drawing it
        // as text shows nothing. Mouse and posted events are not paste.
        if (*pasting && !event.is_mouse() && event != Event::Custom &&
            !event.is_cursor_position()) {
            if (!event.is_character() || event.character().empty()) return true;
            const std::string& bytes = event.character();
            for (std::size_t at = 0; at < bytes.size();) {
                if (IsControlCodePoint(Utf8Decode(bytes, at))) return true;
            }
        }

        // Word motion and deletion (the header's WORD EDITING). Not
        // mid-paste: pasted bytes are content, whatever key they spell.
        // A word delete is a step of its own, whatever key it is on
        // (UndoableEditor classifies by the key: on backspace it would merge
        // into the erases before it) -- when it deletes anything: a no-op at
        // the buffer's edge leaves the open run alone.
        const auto apply_word_edit = [&state](WordEdit edit) {
            if (WordDeleteRemoves(state, edit)) state.undo.BreakRun();
            ApplyWordEdit(state, edit);
            return true;   // consumed even at the buffer's edge
        };
        if (!*pasting) {
            if (const auto edit = word_action_of(event)) return apply_word_edit(*edit);
        }

        // The "prompt.clear" action: the whole buffer, wherever the caret is
        // (ctrl+u/ctrl+k only kill one side of it). One undo step like any
        // other edit -- UndoableEditor records it -- so prompt.undo brings an
        // accidental clear back. Not mid-paste: there a matching byte is
        // content. Consumed even when already empty, never typed as text.
        if (!*pasting && clear_check(event)) {
            state.content.clear();
            state.cursor_position = 0;
            state.history_cursor.reset();
            state.history_draft.clear();
            state.list_open = false;
            state.suggestions.clear();
            state.completions.clear();
            state.suggestion_selected = 0;
            return true;
        }

        // The "prompt.newline" action inserts a newline -- its encodings
        // (alt+enter's ESC CR / ESC LF, the kitty and modifyOtherKeys forms)
        // are the key parser's; see the header's NEWLINE comment. Not
        // mid-paste, like every binding: a paste's newlines are its Returns
        // (above), and a printable key it is rebound to is pasted content.
        if (!*pasting && newline_check(event)) {
            InsertNewlineAtCursor(state);
            return true;   // consumed
        }

        // The word edits' fixed aliases, after every declared action above.
        if (!*pasting) {
            if (const auto edit = word_alias_of(event)) return apply_word_edit(*edit);
        }

        // Readline line-editing: prompt.line_start / prompt.line_end /
        // prompt.kill_to_start / prompt.kill_to_end, on ctrl+a/e/u/k by
        // default -- the keys terminal users reach for by reflex. Declared
        // actions, so they are rebindable and listed, and startup says when a
        // global binding takes one (global dispatch runs BEFORE this
        // CatchEvent, so such a key never arrives here). They operate on the
        // WHOLE buffer, not a visual line, matching FTXUI's own Home/End
        // (input.cpp: cursor_position() = 0 / content->size()), so a
        // multi-line prompt behaves the same either way. ctrl+w (delete word
        // backward, also standard readline) is deliberately NOT one: it is
        // the global tab.close binding (keybindings.cpp), and alt+backspace
        // deletes a word. Asked after the actions above, so a key bound to
        // one of those (prompt.clear on ctrl+u, say) is that action. Not
        // mid-paste: there a matching byte is content.
        if (!*pasting) {
            if (key_matches(kLineStartAction, event)) {
                state.cursor_position = 0;
                return true;
            }
            if (key_matches(kLineEndAction, event)) {
                state.cursor_position = static_cast<int>(state.content.size());
                return true;
            }
            const bool kill_to_start = key_matches(kKillToStartAction, event);
            if (kill_to_start || key_matches(kKillToEndAction, event)) {
                const auto pos = std::clamp<std::size_t>(
                    static_cast<std::size_t>(state.cursor_position), 0, state.content.size());
                if (kill_to_start) {
                    state.content.erase(0, pos);
                    state.cursor_position = 0;
                } else {
                    state.content.erase(pos);
                }
                return true;
            }
        }
        // Enter accepts the highlighted suggestion when the list is open,
        // the same as Tab, rather than submitting the raw (incomplete)
        // prefix as a turn/command -- Enter is the more natural "I've chosen
        // this" key, and submitting `/comp` (not a real command) when the
        // user was reaching for `/compact` from the open list was a silent
        // trap. Only when the list is CLOSED does Enter fall through to
        // submit, unchanged from before.
        //
        // EXCEPT when the input already equals the selected completion
        // (trimmed of the trailing space a command completion adds): the
        // user typed the whole command out by hand, so this Enter fell
        // through and hit the (now-identical) "accept" path, which just
        // reinserted the same text and consumed the keystroke -- typing
        // "/help" in full and pressing Enter silently did nothing, requiring
        // a second Enter to actually submit. Falling through to the ordinary
        // submit path below instead.
        if (state.list_open && !state.suggestions.empty() && event == Event::Return) {
            bool already_typed = false;
            if (state.suggestion_selected < static_cast<int>(state.completions.size())) {
                std::string completed = state.completions[state.suggestion_selected];
                while (!completed.empty() &&
                       std::isspace(static_cast<unsigned char>(completed.back()))) {
                    completed.pop_back();
                }
                if (IsCommandNameInProgress(state.content)) {
                    already_typed = (completed == state.content);
                } else if (const auto at =
                               MentionTokenStart(state.content, state.cursor_position)) {
                    // A mention's completion only replaces its OWN token
                    // (accept_suggestion splices over MentionTokenStart..End,
                    // not the whole line), so "already typed" must compare
                    // against that token -- "@" + completed -- not the whole
                    // buffer, which for a mention always also carries the
                    // surrounding prose and can never equal it.
                    const std::size_t end = MentionTokenEnd(state.content, *at);
                    const std::string token = state.content.substr(*at, end - *at);
                    already_typed = (token == "@" + completed);
                }
            }
            if (!already_typed) {
                accept_suggestion();
                return true;
            }
        }
        // Escape with the suggestion list open DISMISSES the list, rather
        // than falling through to whatever the raw Input does with the
        // keystroke: the list previously could not be put away without
        // editing the text (changing the prefix was the only close). Only
        // consumed while the list is open -- an idle Escape with the list
        // closed still reaches the global handler (turn.cancel and friends).
        if (state.list_open && event == Event::Escape) {
            state.list_dismissed_for = state.content;
            state.list_open = false;
            state.suggestions.clear();
            state.completions.clear();
            state.suggestion_selected = 0;
            return true;   // consumed
        }
        if (event == Event::Return) {
            std::string line = state.content;
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) {
                line.pop_back();
            }
            if (line.empty()) return true;
            // Recall history (no arrow-up-to-recall was one of the editor's
            // named gaps). The timeline lives in PromptHistory -- per-tab
            // editors share ONE app-scoped instance (RunTui passes the same
            // pointer to every tab's editor), so up-arrow continuity holds
            // across tab switches; dedup and the 500-entry bound are
            // Record's. The browse position is per-tab (state.history_cursor,
            // not PromptHistory), so submitting always exits browsing for
            // THIS tab only.
            host_ptr->History().Record(line);
            state.history_cursor.reset();
            state.undo.Clear();
            plugins::SubmitLine(*host_ptr, line);
            state.content.clear();
            // The caret and any stashed history draft belong to the line
            // just sent: left set, the next line's editing started from a
            // stale position and ArrowDown restored the old draft.
            state.cursor_position = 0;
            state.history_draft.clear();
            state.list_open = false;
            state.suggestions.clear();
            state.completions.clear();
            return true;   // consumed
        }
        // The suggestion list claims Up/Down ONLY while the user is picking
        // from it -- not while a history browse is in progress
        // (state.history_cursor set): a browse must be walkable in both
        // directions even though a recalled `/cmd` line legitimately re-arms
        // the command list on the next render (the render gate rebuilds it
        // from the typed name). Browsing arrows are history's (the arms
        // below); the list itself stays visible and Tab still completes from
        // it.
        if (!state.history_cursor.has_value() && state.list_open && event == Event::ArrowDown &&
            !state.suggestions.empty()) {
            state.suggestion_selected =
                (state.suggestion_selected + 1) % static_cast<int>(state.suggestions.size());
            return true;
        }
        if (!state.history_cursor.has_value() && state.list_open && event == Event::ArrowUp &&
            !state.suggestions.empty()) {
            state.suggestion_selected = (state.suggestion_selected +
                                         static_cast<int>(state.suggestions.size()) - 1) %
                                        static_cast<int>(state.suggestions.size());
            return true;
        }
        if (state.list_open && event == Event::Tab && !state.suggestions.empty()) {
            accept_suggestion();
            return true;   // consumed
        }
        // Submitted-line recall (readline-like). HISTORY OWNS THE ARROW KEYS
        // WHILE BROWSING -- the guard is `!state.history_cursor.has_value()`,
        // not `!state.list_open`: a recalled `/cmd` line opens the command
        // suggestion list on the NEXT RENDER (IsCommandNameInProgress is
        // true; the render gate at the bottom of this file sets list_open),
        // and with the old guard every further ArrowUp/ArrowDown was eaten
        // by the list-navigation branches above -- history could not be
        // walked past the first '/'-leading entry ("history can't go up
        // once you get to the first / command"). While state.history_cursor
        // is set, the user is BROWSING, not picking a completion: Up/Down walk the
        // timeline, and a suggestion list armed on the recalled line is
        // stale by construction (it described the content before the
        // recall) -- dismissed here, on the same keypress. Any list the
        // recalled line genuinely deserves re-arms from the render gate on
        // the first edit (prefix change re-derives the match). Tab still
        // completes while browsing (its branch at the top is not
        // history-gated) -- completing a recalled line is a reasonable edit.
        // Browsing starts from single-line drafts only: a multi-line draft (built with Alt+Enter)
        // has its own use for Up -- moving the cursor up a line -- and
        // recalling history over it silently discarded the draft. Falling
        // through hands the event to the wrapped Input, which moves the
        // cursor up a LOGICAL line (FTXUI's Input knows only '\n' lines,
        // not the soft-wrapped rows drawn here).
        plugins::PromptTimeline& hist = host_ptr->History();
        const auto& entries = hist.Entries();
        const auto recalled = [&] {
            return entries[static_cast<std::size_t>(*state.history_cursor - hist.FirstSeq())];
        };
        // Only meaningful over a non-empty timeline (FirstSeq + size - 1
        // underflows on an empty one): every use below is guarded.
        const std::uint64_t newest_seq =
            entries.empty() ? 0 : hist.FirstSeq() + entries.size() - 1;
        // A position the timeline trimmed away (another tab recorded past
        // the bound) has no entry left: Up starts over from the newest and
        // Down goes on to the oldest still there. The position stays set
        // meanwhile -- resetting it lost the draft Down returns to, and
        // over a recalled multi-line entry Up could not browse again.
        const bool trimmed =
            state.history_cursor.has_value() && *state.history_cursor < hist.FirstSeq();
        // Already browsing, a recalled multi-line entry is history's too:
        // gating on its '\n' left Up moving the caret and every older entry
        // out of reach.
        if (event == Event::ArrowUp && !entries.empty() &&
            (state.history_cursor.has_value() ||
             state.content.find('\n') == std::string::npos)) {
            // Every recall dismisses whatever suggestion list is showing
            // (see the guard comment above): it belonged to the text being
            // replaced. Walking OLDER while already browsing keeps going
            // from the current position.
            state.list_open = false;
            state.suggestions.clear();
            state.completions.clear();
            state.suggestion_selected = 0;
            if (!state.history_cursor.has_value()) {
                state.history_draft = state.content;
                state.history_cursor = newest_seq;
            } else if (trimmed) {
                state.history_cursor = newest_seq;
            } else if (*state.history_cursor > hist.FirstSeq()) {
                --*state.history_cursor;
            }
            state.content = recalled();
            // FTXUI's Input only CLAMPS cursor_position into content's new
            // bounds after an external splice -- it never MOVES it -- so
            // without this the caret stayed wherever it was in the PREVIOUS
            // line's text, landing mid-word (or past the end, silently
            // clamped) in the recalled one instead of at the end the way a
            // shell's history recall behaves.
            state.cursor_position = static_cast<int>(state.content.size());
            return true;
        }
        if (event == Event::ArrowDown && state.history_cursor.has_value()) {
            state.list_open = false;
            state.suggestions.clear();
            state.completions.clear();
            state.suggestion_selected = 0;
            if (entries.empty() || *state.history_cursor >= newest_seq) {
                state.history_cursor.reset();
                state.content = state.history_draft;
            } else {
                state.history_cursor = trimmed ? hist.FirstSeq() : *state.history_cursor + 1;
                state.content = recalled();
            }
            state.cursor_position = static_cast<int>(state.content.size());
            return true;
        }

        // After every character edit, the @-mention match must re-derive --
        // the query itself fires from the render gate below -- no timers, no
        // threads; frame timing carries it. But the DERIVATION moved OUT of
        // this handler (along with the '/'+name command match, once
        // here too): this handler runs BEFORE the wrapped Input applies the
        // event (see ftxui's catch_event.cpp, quoted in the comment below),
        // so the state.content/cursor_position reads were one keystroke
        // stale -- after "@ab" the debounce queried "a", a Backspace queried
        // the prefix INCLUDING the char about to be deleted, and a bare "@"
        // never armed at all. Both matches now derive at render time (below
        // in the Renderer), reading content AFTER Input has applied every
        // event so far this frame. Only bookkeeping that reads nothing of
        // the buffer stays here.
        // Editing a recalled line exits browsing: UndoableEditor resets the
        // position after ANY change of the text (a no-op Backspace at the
        // start changes nothing, so it keeps browsing).

        // Click-to-position, re-implemented from the render pass's geometry
        // (mouse_map): the wrapped Input's own mouse handling relied on
        // reflected boxes inside ITS rendered element, which is no longer
        // what the frame draws (see the Renderer below). Row from the screen
        // y (the rendered window starts at mouse_map->first_row), byte offset
        // from the click column. Everything else (wheel, drag, clicks on the
        // suggestion list or elsewhere) falls through untouched.
        if (event.is_mouse()) {
            // Event::mouse() is not const in FTXUI 7, so take a copy of the
            // (plain-value) event rather than const_cast.
            Event mutable_event = event;
            const auto& mouse = mutable_event.mouse();
            if (mouse.button == ftxui::Mouse::Left &&
                mouse.motion == ftxui::Mouse::Pressed &&
                mouse_map->box.Contain(mouse.x, mouse.y) && !mouse_map->wrap.lines.empty()) {
                const std::size_t row_index =
                    static_cast<std::size_t>(mouse.y - mouse_map->box.y_min) +
                    mouse_map->first_row;
                if (row_index < mouse_map->wrap.lines.size()) {
                    const PromptVisualLine& row = mouse_map->wrap.lines[row_index];
                    const auto target = static_cast<std::size_t>(
                        std::max(mouse.x - mouse_map->box.x_min - kPromptGutter, 0));
                    // Largest byte offset whose column position fits before
                    // the click column, never splitting a code point: a wide
                    // glyph clicked on its first column selects the glyph, on
                    // its second the position stays at its start.
                    std::size_t off = 0;
                    std::size_t col = 0;
                    std::size_t best = 0;
                    while (off < row.text.size()) {
                        const std::size_t cp_cols =
                            Utf8CharColumnWidth(Utf8Decode(row.text, off));
                        if (col + cp_cols > target) break;
                        col += cp_cols;
                        best = off;
                    }
                    state.cursor_position =
                        static_cast<int>(row.begin + best);
                }
                return true;   // a press inside the prompt body is ours
            }
        }
        // Typed control bytes nothing above took -- a ctrl+letter no action
        // is bound to, a line key the user moved -- are not text: they draw
        // nothing and would ride the message unseen. Swallowed, never handed
        // to the Input; an event with printable text in it goes on whole.
        if (!*pasting && event.is_character() && !event.character().empty()) {
            const std::string& bytes = event.character();
            bool all_control = true;
            for (std::size_t at = 0; at < bytes.size() && all_control;) {
                all_control = IsControlCodePoint(Utf8Decode(bytes, at));
            }
            if (all_control) return true;
        }
        return false;   // everything else goes to the Input
    });

    auto undoable = Make<UndoableEditor>(with_events, state, pasting, key_matches);

    return Renderer(undoable,
                    [=, &state, &theme, cached_command_prefix = std::string(),
                     cached_command_suggestions = std::vector<std::string>(),
                     cached_command_catalog =
                         std::shared_ptr<const std::vector<CommandCatalogEntry>>(),
                     has_cached_command = false, cached_mention_prefix = std::string(),
                     has_cached_mention = false]() mutable {
        using namespace ftxui;

        // The '/'+name command catalog match: read HERE, after Input has
        // applied every event so far this frame, not from the character
        // handler above (see its comment for why that read was stale).
        // IsCommandNameInProgress, not "prefix non-empty": a bare "/" has an
        // EMPTY prefix (CommandPrefixOf("/") == ""), and that must still
        // mean "list every command" (rfind("", 0) == 0 matches any name),
        // not "not a command line".
        // The catalog core offers is already the focused tab's usable set
        // (its session gate applied).
        const auto catalog = IsCommandNameInProgress(state.content) ? host_ptr->Commands() : nullptr;
        if (catalog != nullptr) {
            const std::string command_prefix = CommandPrefixOf(state.content);

            // Skip the catalog scan (and its per-entry string concatenation)
            // when nothing that could change the result has: same catalog
            // snapshot, same prefix, AND state.suggestions still holds
            // exactly what THIS closure last wrote there. That third check
            // is what makes this safe rather than merely fast -- it
            // self-heals against an external clear (accept_suggestion's
            // Tab/Enter handling, the character handler's re-arm) without
            // this closure needing to know about either: a mismatch just
            // falls through to the full rebuild below, same as a cache miss.
            // This runs every frame (~20 Hz) for as long as a command name
            // is being typed; the catalog is small and fixed since connect,
            // but re-walking it and re-concatenating every entry's display
            // string on every frame was still pure waste whenever nothing
            // had actually changed.
            // The catalog snapshot too: a background refresh (a command file
            // added to the project) replaces it, and the pointer's identity
            // is exactly "did it change". Held here, so it cannot be freed
            // and its address reused while this closure still compares it.
            const bool cache_hit = has_cached_command && catalog == cached_command_catalog &&
                                   command_prefix == cached_command_prefix &&
                                   state.suggestions == cached_command_suggestions;
            if (!cache_hit) {
                std::vector<std::string> suggestions;
                std::vector<std::string> completions;
                for (const auto& entry : *catalog) {
                    if (entry.name.rfind(command_prefix, 0) != 0) continue;
                    std::string display = "/" + entry.name + "  ·  " + entry.summary;
                    if (entry.submits_prompt) display += "  (submits a prompt as your turn)";
                    if (entry.runs_beside_turn) display += "  (runs during a turn)";   // see help_view
                    suggestions.push_back(std::move(display));
                    completions.push_back("/" + entry.name + " ");
                }
                // Only touch the selection when the matched SET actually
                // changed -- resetting suggestion_selected unconditionally
                // would undo an ArrowUp/ArrowDown the user just made while
                // the prefix stayed put.
                if (suggestions != state.suggestions) {
                    state.suggestions = std::move(suggestions);
                    state.completions = std::move(completions);
                    state.suggestion_selected = 0;
                }
                has_cached_command = true;
                cached_command_catalog = catalog;
                cached_command_prefix = command_prefix;
                cached_command_suggestions = state.suggestions;
            }
            state.list_open = !state.suggestions.empty();
            state.query_pending = false;
            state.query_pending_hint.store(false, std::memory_order_release);
            // Left mention mode for command mode: nothing to remember, so a
            // return to a mention token re-arms from scratch (otherwise a
            // re-entered token with an unchanged prefix would look cached
            // and never query again).
            has_cached_mention = false;
        } else {
            has_cached_command = false;   // left command-name mode: nothing to remember
            if (IsCommandNameInProgress(state.content)) {
                // A command line before the catalog arrives completes to
                // nothing -- and the mention path below is skipped for it,
                // so a list or a mention query left from the text before
                // the '/' must go here: the query would install paths over
                // the command, and its hint keep the redraw pump running.
                if (!state.suggestions.empty() || state.query_pending) {
                    state.suggestions.clear();
                    state.completions.clear();
                    state.suggestion_selected = 0;
                    state.query_pending = false;
                    state.query_pending_hint.store(false, std::memory_order_release);
                }
                state.list_open = false;
                has_cached_mention = false;
            }
        }

        // The '@'+name mention match: derived HERE like the command catalog
        // above, reading state.content AFTER Input has applied every event
        // so far this frame (the old arming ran in the character handler and
        // was one keystroke stale for the same reason -- see that handler's
        // comment). Anchored at the cursor, so it tracks the token the
        // cursor sits in RIGHT NOW. A bare "@" is a live query too: its
        // empty prefix resolves immediately to an empty answer with no RPC
        // (app.cpp's `suggest` lambda), so arming it is free and the empty
        // answer simply keeps the list closed.
        if (!IsCommandNameInProgress(state.content)) {
            const bool in_token =
                MentionTokenStart(state.content, state.cursor_position).has_value();
            const std::string prefix =
                in_token ? MentionPrefixAt(state.content, state.cursor_position) : std::string();
            // No live token means nothing may stay completable: vectors held
            // over from the command path (the "/se" then three-backspaces
            // regression) or from an answer that landed after its token died
            // must go, or the next token change could splice a stale entry.
            // The empty-check makes this a no-op on every steady-state frame.
            if (!in_token && !state.suggestions.empty()) {
                state.suggestions.clear();
                state.completions.clear();
                state.suggestion_selected = 0;
                state.query_pending = false;
                state.query_pending_hint.store(false, std::memory_order_release);
            }
            if (in_token != has_cached_mention || prefix != cached_mention_prefix) {
                // The token appeared, left, or the typed prefix moved past
                // the cached one: the old list matches text that is no
                // longer under the cursor, and Tab within the debounce
                // window would complete the STALE entry. Clear it and re-arm
                // the debounce -- what the character handler used to do on
                // every edit. The list re-opens when the fresh answer lands.
                state.suggestions.clear();
                state.completions.clear();
                state.suggestion_selected = 0;
                state.query_at = std::chrono::steady_clock::now() + kSuggestDebounce;
                state.pending_prefix = prefix;
                state.query_pending = in_token;
                // Mirrored for the redraw pump (RunTui, a different thread) --
                // see PromptEditorState::query_pending_hint.
                state.query_pending_hint.store(in_token, std::memory_order_release);
                has_cached_mention = in_token;
                cached_mention_prefix = prefix;
            }
            state.list_open = in_token && !state.suggestions.empty();
        }

        // The debounce gate: once the delay has passed and the prefix is
        // unchanged, ask the server. suggest() returning nullopt means the
        // async fetch is still in flight (T2) -- keep polling on later
        // frames rather than treating "not yet" as "empty"; a changed
        // prefix re-arms pending_prefix/query_at in the mention match above
        // and this check
        // naturally moves on to the newer prefix, which is what makes a
        // stale answer harmless once it eventually arrives (see
        // AppState::RequestSuggestPaths / the `suggest` lambda in app.cpp).
        // A resolved-but-empty answer closes the list, same as before.
        if (state.query_pending && std::chrono::steady_clock::now() >= state.query_at) {
            if (auto result = host_ptr->Mentions(state.pending_prefix)) {
                state.suggestions = std::move(*result);
                state.completions = state.suggestions;
                state.query_pending = false;
                state.query_pending_hint.store(false, std::memory_order_release);
                state.list_open = !state.suggestions.empty();
            }
        }

        // A list Escape dismissed stays down while the text is the same.
        if (state.list_dismissed_for.has_value()) {
            if (*state.list_dismissed_for == state.content) {
                state.list_open = false;
            } else {
                state.list_dismissed_for.reset();
            }
        }

        Elements lines;
        lines.push_back(separator() | color(theme.ColorFor("border_unfocused")));

        // The prompt body: SOFT-WRAPPED. FTXUI's Input renders one terminal
        // row per LOGICAL line (a split at '\n' and nothing else), so a long
        // single-line prompt scrolled horizontally and could not be reviewed
        // before sending. The editor therefore renders its own DOM from
        // WrapPromptContent's visual lines; the wrapped Input stays in the
        // component tree (it still owns every key event) -- only its Render()
        // output is replaced, which is also why click-to-position had to move
        // into the CatchEvent above.
        // At the editor's own width: a side view docked beside it takes the
        // rest of the terminal's (HostUi::MainColumns).
        const ftxui::Dimensions term = ftxui::Terminal::Size();
        const int main_columns = ui != nullptr ? ui->MainColumns() : 0;
        const int columns = main_columns > 0 ? main_columns : term.dimx;
        const PromptWrapResult wrap = WrapPromptContent(
            state.content, static_cast<std::size_t>(std::max(state.cursor_position, 0)),
            static_cast<std::size_t>(std::max(columns - kPromptGutter - kCaretCell, 0)));

        // Visible window over the wrapped rows: at most half the screen (min
        // 4), always holding the caret row. It moves only as far as the caret
        // left it, so moving up through a tall draft shows the rows below
        // the caret too; and it never hangs past the draft's end once the
        // draft shrinks.
        const std::size_t cap =
            std::max(kMinPromptRows, static_cast<std::size_t>(std::max(term.dimy, 0)) / 2);
        std::size_t first_row = std::min(state.first_row, wrap.lines.size() > cap
                                                              ? wrap.lines.size() - cap
                                                              : std::size_t{0});
        if (wrap.cursor_row < first_row) first_row = wrap.cursor_row;
        if (wrap.cursor_row >= first_row + cap) first_row = wrap.cursor_row - cap + 1;
        state.first_row = first_row;
        const std::size_t last_row = std::min(wrap.lines.size(), first_row + cap);

        // Focused: the terminal's bar cursor AND a painted cell (CaretStyle).
        // The bar alone was easy to lose -- thin, blinking, hollow or gone
        // while the window is unfocused. The painted cell is frame content,
        // so it is always where the caret is. Not a block cursor: on top of
        // the painted cell it would invert it straight back.
        const ftxui::Decorator caret_deco =
            input->Focused() ? CaretStyle(theme) | ftxui::Decorator(ftxui::focusCursorBarBlinking)
                             : ftxui::Decorator(ftxui::focus);

        // text() draws a tab as nothing, while the wrap math counts it as
        // one column (Utf8CharColumnWidth): shown as one space, the caret
        // and click mapping line up. Display only -- the buffer keeps the tab.
        const auto shown = [](std::string row_text) {
            std::replace(row_text.begin(), row_text.end(), '\t', ' ');
            return ftxui::text(std::move(row_text));
        };
        Elements body;
        if (state.content.empty()) {
            // Placeholder, decorated the way FTXUI's own Input renders one:
            // dim text with the caret parked at the row start -- on the first
            // glyph only, so the painted caret is one cell, not the line.
            const std::string placeholder = kPromptPlaceholder;
            body.push_back(hbox({text(placeholder.substr(0, 1)) | Muted(theme) | caret_deco,
                                 // paragraph: on a narrow terminal the
                                 // hint's tail wraps instead of clipping.
                                 paragraph(placeholder.substr(1)) | Muted(theme)}));
        } else {
            const auto cursor_byte = static_cast<std::size_t>(
                std::clamp(state.cursor_position, 0, static_cast<int>(state.content.size())));
            for (std::size_t k = first_row; k < last_row; ++k) {
                const PromptVisualLine& row = wrap.lines[k];
                if (k != wrap.cursor_row) {
                    body.push_back(shown(row.text));
                    continue;
                }
                // The caret row: split at the cursor byte so the glyph under
                // it carries the terminal cursor. focusCursor* both shapes
                // the cursor and anchors any enclosing frame's scroll --
                // exactly how FTXUI's own Input decorates its caret cell.
                const std::size_t offset = cursor_byte - row.begin;
                std::size_t glyph_end = offset;
                if (glyph_end < row.text.size()) {
                    Utf8Decode(row.text, glyph_end);
                }
                const std::string glyph =
                    offset < row.text.size() ? row.text.substr(offset, glyph_end - offset)
                                             : std::string(" ");   // caret past the last glyph
                body.push_back(hbox({shown(row.text.substr(0, offset)),
                                     shown(glyph) | caret_deco,
                                     shown(row.text.substr(glyph_end))}));
            }
        }
        // The gutter: "❯ " marks where input goes (on the first logical row
        // only), two spaces keep the wrapped rows aligned under it. A window
        // scrolled over a taller draft says so: "↑" atop it while rows hide
        // above, "↓" at its foot while rows hide below.
        //
        // The prompt mark in the focused color only while the prompt has
        // the keyboard: a panel or modal holding it must not look like
        // typing goes here.
        const ftxui::Color mark =
            theme.ColorFor(input->Focused() ? "border_focused" : "border_unfocused");
        for (std::size_t k = 0; k < body.size(); ++k) {
            const bool first_line = k == 0 && first_row == 0;
            const bool more_above = k == 0 && first_row > 0;
            const bool more_below = k + 1 == body.size() && last_row < wrap.lines.size() &&
                                    !state.content.empty();
            Element gutter = first_line   ? text("❯ ") | color(mark) | bold
                             : more_above ? text("↑ ") | Muted(theme)
                             : more_below ? text("↓ ") | Muted(theme)
                                          : text("  ");
            body[k] = hbox({std::move(gutter), std::move(body[k])});
        }
        // Publish the geometry the mouse handler maps clicks against (see
        // PromptMouseMap): the rendered vbox is exactly `last_row -
        // first_row` tall starting at first_row, so y -> row is arithmetic
        // (and x is offset by the gutter).
        mouse_map->wrap = wrap;
        mouse_map->first_row = first_row;
        // Body text role, not the terminal's own foreground.
        lines.push_back(vbox(std::move(body)) | color(theme.ColorFor("assistant_message")) |
                        reflect(mouse_map->box));

        if (state.list_open) {
            Elements items;
            for (int i = 0; i < static_cast<int>(state.suggestions.size()); ++i) {
                const bool selected = i == state.suggestion_selected;
                auto item = text("  " + state.suggestions[i]);
                item |= color(selected ? theme.ColorFor("border_focused")
                                       : theme.ColorFor("system_message"));
                if (selected) {
                    item |= bold;
                    // The DOM scroll anchor (not keyboard focus -- see
                    // ChatView's row cursor for the same pattern): keeps the
                    // selected row inside the capped, scrollable viewport
                    // below as Up/Down moves past its edge.
                    item |= focus;
                }
                items.push_back(std::move(item));
            }
            // Capped and scrollable: an unbounded list (a broad "/" or "@"
            // prefix against a large catalog) used to grow as tall as it
            // needed, squeezing the transcript above it out of view.
            //
            // Decorator ORDER is load-bearing (FTXUI 7): `yframe` must wrap
            // the content and `size` must wrap the FRAME. The reverse --
            // size | yframe -- broke scrolling entirely: Size::SetBox clamps
            // the content's box to the cap, but the frame's own requirement
            // min_y shrinks to the cap too, so when the surrounding layout
            // hands the frame MORE than the cap the frame sees
            // "internal == external, nothing to scroll" (dy clamps to 0) and
            // the content below the cap is simply CLIPPED -- arrowing down
            // past the edge stopped moving the view. yframe-first keeps the
            // full content height inside the frame, so the `focus` anchor on
            // the selected row actually scrolls it into view.
            //
            // The list shares the prompt's budget (`cap`, half the screen):
            // on a short terminal the draft plus a full list used to outgrow
            // the screen and push the status bar off it. At least one row,
            // which scrolls.
            const int body_rows = state.content.empty() ? 1 : static_cast<int>(last_row - first_row);
            const int list_rows =
                std::clamp(static_cast<int>(cap) - body_rows, 1, kSuggestionListMaxHeight);
            lines.push_back(vbox(std::move(items)) | yframe | size(HEIGHT, LESS_THAN, list_rows) |
                            vscroll_indicator);
        }
        return vbox(std::move(lines));
    });
}

}  // namespace minimal::client::prompt_editor
