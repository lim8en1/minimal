# memory-view

The client half of the memory plugin pair: the modal a bare `/memory` opens,
over the server-side memory plugin's endpoint for the focused session's
project. A tab with no session yet sends the directory its session will
start in instead.

- **List** -- budget use in the title (`memory · 1840 / 3000 tokens`), one
  row per saved entry: type, scope, cost, `pin` for a pinned fact, name and
  description, then a body preview. Type to filter. A row wider than the
  window is cut on the right, so the fixed columns always show. Without a
  project it shows global entries only; for an untrusted project it says
  how many entries are not loaded.
- **Enter** opens an entry: its full text (↑↓, pgup/pgdn scroll) and the file
  it lives in.
- **ctrl+d** in the list, or **d** on an entry, deletes it after a
  confirmation.

Escape steps back from an entry or a confirmation, and closes the list.
