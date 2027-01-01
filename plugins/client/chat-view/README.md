# chat-view

The chat: the TUI's body, one per tab.

## What it adds

The exclusive, required chat-surface slot (`sdk/chat.hpp` `ChatSurface`):
the transcript and the turn in flight -- rows through the message and display
renderers (bundled: `chat-renderers`), live markdown streamed as it arrives,
live tool rows with their clocks, queued messages (click one to cancel it),
row folding, timestamps, and line-granular scrolling that holds still while
you read. Its keys are rebindable in `keybindings.json`: `chat.scroll_up`,
`chat.scroll_down`, `chat.scroll_bottom`, `chat.row_up`, `chat.row_down`,
`chat.toggle_collapse`, `chat.toggle_collapse_all`, `chat.toggle_timestamps`,
`chat.toggle_thinking_fold`, `chat.toggle_tool_fold`, `chat.copy`,
`chat.copy_code`. The row
cursor (`chat.row_up`/`chat.row_down`) runs through the turn in flight too:
from the bottom its first step lands one row above the newest (in the turn
while one runs), and `chat.toggle_collapse`
on a live tool row shows the tail of its output.

Only the focused tab's chat is kept drawn: a tab that loses focus lets its
drawn rows go (they cost tens of times the transcript's size) and draws them
again when it is focused, where the reader left it -- scroll, folds and row
cursor kept. The surface learns of focus through its own observer
(`OnFocusChanged`).

While the tab shows a run other than its unit's root, a row above the chat
says whose conversation it is, root first: `auth-refactor › explore-api ›
grep-callers`, the shown run in bold (`ChatFrame::breadcrumb`).

## Copying

`chat.copy` (`alt+y`) copies the row cursor's row -- or, with no cursor, the
newest reply -- as its source: the markdown as the model wrote it, a tool's
output (its input while it has none), never the screen's wrapped, guttered
drawing. `/copy` does the same; `/copy N` copies the N-th newest reply.
`chat.copy_code` (`ctrl+alt+y`) copies a fenced code block of that same text
-- the first, then the next on each press, wrapping -- without its fences and
without a final newline, so a paste into a shell does not run it; `/copy code
N` takes the N-th. A double-click copies the row under the pointer (a
collapsible row's click toggles it instead; put the row cursor on it with
`chat.row_up`/`chat.row_down` and use `alt+y` there). A notice says
what was copied, and when it went to the terminal (OSC 52) rather than to a
clipboard command.

Copying is this plugin's (`clipboard.cpp`): the system's command (`pbcopy`;
`wl-copy`, `xclip` or `xsel` on Linux) when the TUI runs on your machine, the
terminal's OSC 52 -- written through core's `HostUi::WriteToTerminal` -- over
SSH or when no command takes it. OSC 52
cannot confirm: Terminal.app ignores it, iTerm2 needs "Applications in
terminal may access clipboard", and tmux needs `set-clipboard on`. Terminals
drop a large sequence silently, so one past 100 KiB (about 75 KiB of text,
base64'd) is not sent: the notice says the text was too large.

Core keeps the data -- the transcript window, scrollback paging
(`chat.load_older`), the live turn -- and hands each tab's pane a `ChatFrame`
every frame. With no chat surface the TUI refuses to start.

## Configuration

`client-plugins.d/chat-view.json`:

- `fold_thinking`, `fold_tools` (`"auto"`, `"expanded"` or `"collapsed"`,
  default `"auto"`): how thinking and tool rows start. The fold toggles
  override them, and are kept across restarts (the plugin's own state).
