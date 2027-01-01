# ask-view

The client half of the `tool-ask` plugin pair. Core has no ask UI; this plugin
supplies both pieces, each keyed by kind `ask` (never by tool name, so an
aliased `ask_user` keeps them):

- **Prompt renderer `ask`**: the modal that the server's `ask_user` tool
  blocks on (`ToolContext::prompt_user`, kind `ask`). A tab answers for
  every run in its unit: a question from a run the chat is not showing has
  an origin line under the title, a badge on the theme's `tool` color --
  `⤷ from <preset> › "<its title>"` -- and where the run sits (`in
  auth-refactor › find callers`), so it is never read as the shown
  session's own.
- **Display renderer `ask`**: the transcript row for the call. It shows every
  question with its answer, or the reason there is none (dismissed, timed
  out, cancelled, no client could answer). It starts expanded because it is
  the user's only record of what they answered once the modal closes.
  chat-view's `fold_tools: "collapsed"` (its `client-plugins.d/chat-view.json`) still collapses it.

## Keys

| Key | While editing |
| --- | --- |
| Enter | Single-pick list: pick the highlighted row and move to the next question. On "Type your own answer" it moves into the text line instead. Checkbox list: next question -- or, with "Type your own answer" ticked and its line still empty, into that line. Text line: next question -- blank, it stays (a blank line is no answer). After the last question it opens the review list, except a lone single-pick question, which submits its pick at once |
| `prompt.newline` (default Alt+Enter) | In the text line: a line break. It is the prompt's own newline key, as `keybindings.json` binds it |
| 1-9 | Single-pick list: pick that row and move on, as Enter does. Checkbox list: toggle that row |
| Space | Pick or toggle the highlighted row. Picking "Type your own answer" (by any key or a click) moves into its text line |
| ↑/↓ | Move the highlight; past a list's first or last row, into the previous or next question |
| Tab | Skip to the next question, leaving this one as it is (from its list or its text line, whose text stays); past the last (even a lone question's) the review list, which shows what goes unanswered |
| Esc | In the text line: back to its list. Elsewhere: dismiss AND stop the turn (Esc is the turn-cancel key everywhere else). Once anything would be sent (a pick, or text in a chosen "Type your own answer"), a second Esc is needed; moving the highlight is not a pick, and "Type your own answer" chosen with no text is no answer |

The text line takes several lines. A paste keeps its line breaks and tabs
(bracketed paste): nothing pasted is a key, so a pasted JSON block never
advances, picks or submits. A paste that lands on a list rather than in the
text line is dropped like stray typing: the keys answer again after an
arrow, Tab or a click. While a paste is under way the hint line says so; if
its end never arrives (another layer hid the modal mid-paste and took it),
Esc ends it.

The line wraps to the modal's width and grows to 8 rows, then scrolls with
the caret (↑/↓ in its margin say rows are hidden); the answer itself is
never cut. It holds up to 16 KiB: past that, typing and pasting add nothing
and the hint line says the answer is full (a reply over the server's bound
would read as a dismissal). The review list shows the first 4 lines of a
longer answer and how many follow; the transcript row, the first 40.

The highlighted row is the cursor: exactly one, in the question that has the
keys. A pick is its marker (◉, ▣), not the highlight. A left click picks or
toggles a row and moves the cursor there; a pointer passing over the modal,
or the wheel, changes nothing.

In the review list, Enter submits and Esc returns to editing. Ctrl+C always
reaches the host's turn-cancel.

## Degrade

With this plugin disabled, the host answers every `ask` prompt `UNAVAILABLE`.
The model is told nobody can answer and decides by itself. The transcript row
falls back to the plain text row.
