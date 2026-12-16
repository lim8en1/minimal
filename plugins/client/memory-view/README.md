# memory-view

The client half of the memory plugin pair: the modal a bare `/memory` opens,
over the server-side memory plugin's endpoint for the focused session's
project.

- **List** -- budget use in the title (`memory · 1840 / 3000 tokens`), one
  row per saved entry: type, scope, `pin` for a pinned fact, name and
  description, with its cost and a body preview muted. Type to filter.
  Without a session it shows global entries only; for an untrusted project
  it says how many entries are not loaded.
- **Enter** opens an entry: its full text (↑↓, pgup/pgdn scroll) and the file
  it lives in.
- **ctrl+d** in the list, or **d** on an entry, deletes it after a
  confirmation.

Escape steps back from an entry or a confirmation, and closes the list.
