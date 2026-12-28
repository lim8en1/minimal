# tab-bar

The row of tabs above the chat.

## What it adds

The exclusive, optional tab-bar slot (`sdk/render.hpp` `TabBar`): one cell per
tab -- a tab is a unit of work: a session and the runs under it, or a run
group (`⧉`) -- with its number, the unit's name, `› <member>` when the chat
shows one of its runs rather than its root, `+N` for the unit's other
sessions, a state glyph and color for the shown member (a spinner while busy,
✓ done, ✗ error), `◌` while the tab only watches a session another client
drives (until your first input there), and `!` when any member waits on you. The focused tab is
highlighted, with a window around it and `«N`/`N»` counts when they do not all
fit. Hidden while one tab of one session is open. Click a cell to focus it.

Core keeps the tabs, their units and order; it hands the bar every tab each
frame. To use a different bar, disable this plugin in `client-plugins.json`
and enable one that registers a `TabBar`; with none there is no bar. A
replacement must show a color-independent mark for a tab that needs
attention.

## Configuration

None.
