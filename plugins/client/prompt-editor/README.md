# prompt-editor

The prompt: where you type messages and /-commands.

## What it adds

The exclusive, required prompt-editor slot (`sdk/prompt_editor.hpp`
`PromptEditorFactory`): a multi-line editor with soft wrap, undo/redo,
up-arrow recall of submitted lines, bracketed paste, and inline suggestion
lists for `@`-mentions and `/`-commands. Its keys are listed in the keymap
help and rebindable in `keybindings.json`: `prompt.newline` (alt+enter),
`prompt.word_left` / `prompt.word_right` (alt+b / alt+f),
`prompt.delete_word_left` (alt+backspace), `prompt.delete_word_right`
(alt+d), `prompt.undo` (alt+z), `prompt.redo` (ctrl+alt+z), `prompt.clear`
(ctrl+alt+u).

Word editing follows readline: a word is a run of letters and digits, and
punctuation, spaces and line breaks separate words. Besides the bound keys,
alt+left/right and ctrl+left/right always move by word and ctrl+backspace
deletes one, so macOS Option+arrow works whichever way the terminal encodes
it (ESC b / ESC f, or the alt+arrow sequence). Fixed readline keys: ctrl+a /
ctrl+e (start / end), ctrl+u / ctrl+k (kill to start / end).

The editor takes at most half the screen, its suggestion list included. A
taller draft scrolls only when the caret leaves the visible rows; `↑` and
`↓` in the gutter say rows are hidden above or below.

Core supplies what it edits against -- the submit paths, the command catalog
for the focused tab, `@`-mention answers, the shared history -- so a
replacement editor (a vim mode, say) gets the same. To use one, disable this
plugin in `client-plugins.json` and enable it. With no editor the TUI refuses
to start.

## Configuration

None.
