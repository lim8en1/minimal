# ui-kit

The widget kit: what every plugin view draws with.

## What it adds

The exclusive, required widget-kit slot (`sdk/widgets.hpp` `WidgetKit`): the
filterable menu, the schema form, the model selector, the list widget and the
modal chrome. Views reach it through `ClientPluginRegistrationContext::widgets`,
never by naming this plugin.

In a filterable menu, typing filters (the highlight stays on its row while
it matches, else lands on the first match), and Esc clears a typed filter
before it closes -- the footer's `esc:` hint says which it will do. In the
schema form, leaving a level with ←/Esc keeps its edits; `x` leaves it
discarding them.

The list widget (`ListView` in a panel, `ListFinder` in a modal) draws the
SDK's `ListModel` (`sdk/list_model.hpp`; the contract is in
[PLUGINS.md](../../../docs/PLUGINS.md), "The list widget"):

- **Embedded**: a header row with the filters' controls -- `[x] chip`s, a
  drop-down's `label: choice ▾`, and the finder's text (`/ text`) when one
  is set -- then the rows in view, sized to the panel (`HostUi::PanelRows`),
  then the view's status line. `❯` marks the cursor's row, `▸`/`▾` a closed or
  open tree row. Navigation only: ↑/↓, page up/down, home/end, ←/→ to fold
  (or to the parent / first child), Enter to choose, `/` for the view's
  finder. Tab walks the header's controls (←/→ too), Space or Enter flips a
  chip or opens a drop-down (↑/↓ and Enter in it, Esc closes it), ↑/↓ or Esc
  go back to the rows. A filter's own key flips its chip (or steps its
  drop-down) wherever the focus is. A click
  flips a chip, opens a drop-down, moves the cursor, chooses the cursor's row
  on a second click, or folds a row on its glyph; the wheel moves the cursor.
  Esc on the rows and any printable key the list does not use are left to
  the host, which gives the keyboard back to the prompt with the key.
- **Finder**: the same, under a text line that takes every printable key
  while it has the focus (Backspace, ctrl+u) -- a filter's printable key
  included, which acts only from a control; Tab moves to the controls
  (other typing there goes back to the text), Enter chooses. Esc closes an
  open drop-down, goes back to the text from a control, clears the text,
  and then closes.

Every list key is a `list.*` action (rebindable in `keybindings.json`) or the
view's own; with no key resolver, the `list.*` defaults. The finder's text
editing (Backspace, ctrl+u) and Escape are fixed.

To restyle every view at once, disable this plugin in `client-plugins.json`
and enable one that registers another kit. With no kit at all the TUI
refuses to start.

## Configuration

None.
