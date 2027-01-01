#pragma once

// A form over a config schema, as an FTXUI component: one row per field
// (grouped by the first path segment), each showing its value, whether it is
// set or a default, whether it applies live or on restart, and whether a
// change is pending a restart; the selected field's doc below. Reusable by
// any view that has a `describe`-shaped description (schema_form_model.hpp)
// and somewhere to send edits -- it validates nothing itself: the owner
// sends the text to whoever owns the schema and reports the answer back
// through the state's status line.
//
// Keys: up/down (k/j) select; enter toggles a boolean, hands an enum or a
// model ref to the owner's chooser (on_pick; without one an enum steps),
// opens the inline editor (enter saves, esc cancels; a secret is typed
// masked), or opens a structured value (a list item, a map entry, a
// schema-less object) as a level of its own, left with esc (kept) or x
// (discarded); space toggles a boolean and steps an enum; e edits a
// structured value's raw JSON on one line; a adds a member to a schema-less
// level; ctrl+up/down (K/J) move a list item; d / delete resets the field to
// its default or deletes an entry (a set secret or an entry asks for a
// second d); c asks the owner to check the values (on_check); left / esc
// goes back (on_back) -- not backspace, often pressed right after the editor
// closed. While `busy` the edit keys are ignored
// (the editor's enter too); the field's details and the status stay pinned
// below the list.
//
// The component implements EscapeAware: it claims Escape while the editor or
// a level (an item, an entry) is open, or when there is an on_back to step
// back to, so a plugin modal host cancels or steps back instead of closing.

#include <functional>
#include <string>

#include <ftxui/component/component.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/widget_types.hpp"

namespace minimal::client::ui_kit {

// `source` is read on every render and event -- it must be cheap (a copy of
// the owner's latest state under its lock).
ftxui::Component MakeSchemaForm(std::function<SchemaFormState()> source,
                                 SchemaFormCallbacks callbacks, const Theme& theme);

}  // namespace minimal::client::ui_kit
