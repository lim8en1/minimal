#include "prompt_editor_factory.hpp"

#include <atomic>
#include <chrono>
#include <string>

#include "prompt_editor.hpp"

namespace minimal::client::prompt_editor {

namespace {

class Editor final : public plugins::PromptEditor {
public:
    Editor(plugins::PromptEditorHost& host, const Theme& theme, const plugins::HostUi* ui)
        : component_(MakePromptEditor(theme, state_, host, pasting_, ui)) {}

    ftxui::Component component() override { return component_; }
    std::string Text() const override { return state_.content; }
    void SetText(const std::string& text) override {
        // One undo step of its own: undo brings back the draft it replaced,
        // and the redo stack (steps of that draft) goes, as for any edit.
        if (text != state_.content) {
            state_.undo.Record({state_.content, state_.cursor_position}, PromptUndo::Kind::Other,
                               static_cast<int>(text.size()), /*breaks_run=*/true,
                               std::chrono::steady_clock::now());
        }
        state_.content = text;
        state_.cursor_position = static_cast<int>(state_.content.size());
        state_.history_cursor.reset();
        // The list answered the old text; the next frame derives the new
        // text's list, and until then no list claims a key.
        state_.list_open = false;
    }

    bool Claims(const ftxui::Event& event) const override {
        using ftxui::Event;
        // Mid-paste every key is the paste's: a pasted control byte or an
        // escape sequence spelling a binding's key (0x0F, ESC o) ran that
        // binding before the editor could drop it as content.
        if (*pasting_) return !event.is_mouse() && event != Event::Custom;
        // An open @/-suggestion list owns its navigation, accept and dismiss
        // keys ahead of every binding (busy-turn Escape, a focused panel's
        // Tab/arrows/Return).
        return state_.list_open &&
               (event == Event::Tab || event == Event::ArrowUp || event == Event::ArrowDown ||
                event == Event::Escape || event == Event::Return);
    }

    bool WantsFrames() const override {
        return state_.query_pending_hint.load(std::memory_order_acquire);
    }

    // The modal will swallow the paste's end marker.
    void OnFocusLost() override { *pasting_ = false; }

private:
    PromptEditorState state_;
    std::shared_ptr<bool> pasting_ = std::make_shared<bool>(false);
    ftxui::Component component_;   // last: built over state_ and pasting_
};

}  // namespace

std::vector<plugins::DeclaredAction> Factory::Actions() const {
    std::vector<plugins::DeclaredAction> actions{
        // Plain Enter submits; this inserts a line. See prompt_editor.hpp's
        // NEWLINE comment for why alt+enter, and the macOS caveat.
        {"prompt.newline", "alt+enter", "insert a newline"},
        // readline's word keys, and what macOS Option+left/right sends (ESC b
        // / ESC f). Each also answers fixed aliases (WordEditAliases).
        {std::string(kWordLeftAction), "alt+b", "move a word left (also alt+left, ctrl+left)"},
        {std::string(kWordRightAction), "alt+f",
         "move a word right (also alt+right, ctrl+right)"},
        {std::string(kDeleteWordLeftAction), "alt+backspace",
         "delete the word before the caret (also ctrl+backspace)"},
        {std::string(kDeleteWordRightAction), "alt+d", "delete the word after the caret"},
        // Not ctrl+z: the terminal's suspend key.
        {"prompt.undo", "alt+z", "undo the last prompt edit"},
        {"prompt.redo", "ctrl+alt+z", "redo the undone prompt edit"},
        // Not escape (turn.cancel). readline's ctrl+u widened to the whole
        // buffer, in the ctrl+alt+letter family.
        {"prompt.clear", "ctrl+alt+u", "clear the prompt"},
        // readline's line keys, over the whole buffer (a multi-line prompt
        // included). Declared rather than fixed, so a global binding on one
        // is said at startup and the user can move them.
        {std::string(kLineStartAction), "ctrl+a", "move to the start of the prompt"},
        {std::string(kLineEndAction), "ctrl+e", "move to the end of the prompt"},
        {std::string(kKillToStartAction), "ctrl+u", "delete everything before the caret"},
        {std::string(kKillToEndAction), "ctrl+k", "delete everything after the caret"},
    };
    // The fixed aliases, so startup can say when a global binding takes one.
    for (auto& action : actions) {
        for (const auto& alias : WordEditAliases()) {
            const bool mine =
                (action.id == kWordLeftAction && alias.edit == WordEdit::Left) ||
                (action.id == kWordRightAction && alias.edit == WordEdit::Right) ||
                (action.id == kDeleteWordLeftAction && alias.edit == WordEdit::DeleteLeft) ||
                (action.id == kDeleteWordRightAction && alias.edit == WordEdit::DeleteRight);
            if (mine) action.fixed_keys.emplace_back(alias.spec);
        }
    }
    return actions;
}

std::unique_ptr<plugins::PromptEditor> Factory::Make(plugins::PromptEditorHost& host,
                                                     const Theme& theme) const {
    return std::make_unique<Editor>(host, theme, ui_);
}

}  // namespace minimal::client::prompt_editor
