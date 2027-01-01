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
(ctrl+alt+u), and readline's line keys `prompt.line_start` /
`prompt.line_end` (ctrl+a / ctrl+e: the start / end of the whole prompt) and
`prompt.kill_to_start` / `prompt.kill_to_end` (ctrl+u / ctrl+k: delete
before / after the caret, one undo step each). A key that sends only
control bytes (a ctrl+letter, say) and that no action takes types nothing.

Word editing follows readline: a word is a run of letters and digits (any
non-ASCII character counts as a letter, punctuation such as `—` included),
and ASCII punctuation, spaces and line breaks separate words. Besides the bound keys,
alt+left/right and ctrl+left/right always move by word and ctrl+backspace
deletes one, so macOS Option+arrow works whichever way the terminal encodes
it (ESC b / ESC f, or the alt+arrow sequence). On macOS the alt keys need Option sent
as Meta/Esc (docs/CONFIGURATION.md); without it Option+letter types its
character (`∫`, `ƒ`, `∂`), which the editor always keeps as text.

Up/Down walk the submitted lines once the draft is a single line (or a
recalled one); any edit of a recalled line -- typing, a newline, a kill, a
word delete, a paste, a completion -- makes it a draft of its own, so a
later Up/Down never throws the edit away.

The draft takes at most half the screen (never less than four rows); an open
suggestion list adds its rows below it. A taller draft scrolls only when the
caret leaves the visible rows; `↑` and
`↓` in the gutter say rows are hidden above or below.

Core supplies what it edits against -- the submit paths, the command catalog
for the focused tab, `@`-mention answers, the shared history -- so a
replacement editor (a vim mode, say) gets the same. To use one, disable this
plugin in `client-plugins.json` and enable the replacement. With no editor
the TUI refuses to start; an editor whose factory throws leaves that tab
without a prompt (logged).

## Configuration

None.
