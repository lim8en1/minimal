# ui-kit

The widget kit: what every plugin view draws with.

## What it adds

The exclusive, required widget-kit slot (`sdk/widgets.hpp` `WidgetKit`): the
filterable menu, the schema form, the model selector and the modal chrome.
Views reach it through `ClientPluginRegistrationContext::widgets`, never by
naming this plugin.

In a filterable menu, typing filters (the highlight stays on its row while
it matches, else lands on the first match), and Esc clears a typed filter
before it closes -- the footer's `esc:` hint says which it will do. In the
schema form, leaving a level with ←/Esc keeps its edits; `x` leaves it
discarding them.

To restyle every view at once, disable this plugin in `client-plugins.json`
and enable one that registers another kit. With no kit at all the TUI
refuses to start.

## Configuration

None.
