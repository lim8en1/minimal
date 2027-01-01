#pragma once

// The widget kit slot: the standard widgets views are built from. The
// contracts (rows, specs, callbacks, state) are widget_types.hpp.

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widget_types.hpp"

namespace minimal::client::plugins {

// --- The list widget ------------------------------------------------------

// What a row renderer knows about the row it draws.
struct ListRowContext {
    int depth = 0;            // 0 = the top level
    bool has_children = false;
    bool unfolded = false;
    bool selected = false;    // the cursor's row
};

// What a view hands the kit's list (WidgetKit::ListView / ListFinder) beside
// its model (list_model.hpp).
struct ListViewSpec {
    // The embedded list's header label ("background"), the finder's title.
    std::string title;
    // Shown when the first page came back empty.
    std::string empty_message = "(nothing here)";
    // Draws one row's content; the kit adds the cursor, the indent and the
    // fold glyph around it. Called for the rows in view only, every frame:
    // cheap. A throw draws the row as an error line.
    std::function<ftxui::Element(const ListRow& row, const ListRowContext& context)> render_row;
    // A line under the rows ("2 running, 3 finished"), composed per render;
    // unset or "" = none.
    std::function<std::string()> status_line;
    // The keys of ListActions() and of the filters' own actions, as
    // keybindings.json bound them (ClientPluginRegistrationContext::keys).
    // Null: ListActions()'s defaults, and no key for a filter's own action
    // (its default is the view's declaration, which the kit does not see).
    const plugins::ActionKeys* keys = nullptr;
    // The embedded list's panel height (HostUi::PanelRows), read per render:
    // it draws the rows that fit. Null, or 0 answered: kit's default rows.
    const plugins::HostUi* ui = nullptr;
    // The embedded list's header for a narrow column (a side view): each
    // toggle by its short label (its label when it has none), ticked or
    // not, each drop-down by its current choice alone, cut short -- no
    // group labels, no title.
    bool compact_header = false;
};

struct ListViewCallbacks {
    // Enter (list.select) or a click on the cursor's row.
    std::function<void(const ListRow& row)> on_select;
    // list.find in the embedded list: the view opens its finder (a modal
    // view of its own, HostUi::ShowView). Unset: the key does nothing.
    std::function<void()> on_find;
    // The finder's Escape on an empty text (one with text clears it first):
    // the view closes it (HostUi::CloseView). The TUI's modal host closes a
    // plugin modal on Escape itself unless its root wants the key
    // (EscapeAware -- the finder does while it has text, a focused control
    // or an open drop-down), so there this may not be called.
    std::function<void()> on_close;
};

// --- Widget kit (EXCLUSIVE) ------------------------------------------------

// The standard widgets views are built from: the filterable menu every
// picker is, the schema form, the modal chrome. A view asks the kit
// (ClientPluginRegistrationContext::widgets) rather than building its own,
// so replacing the kit -- disable the default, register another -- restyles
// every view built on it at once. The contracts (rows, specs, callbacks,
// state) are widget_types.hpp; a kit owns only how they look and behave.
// The slot is required: the bundled ui-kit fills it.
//
// The theme comes with every call: plugins load before the theme does. The
// reference outlives what the call returns, and /theme changes the object
// in place: a component keeps the reference and reads its colors per
// render -- a copy would keep the startup palette after a theme switch.
// The same for ListViewSpec's borrowed pointers: they outlive the component.
class WidgetKit {
public:
    virtual ~WidgetKit() = default;

    // A type-to-filter list in a modal window. `build_rows` runs on every
    // keystroke and every rebuild: cheap and side-effect free. A throw from it
    // (or from SchemaForm's `source`) propagates to the view host, which
    // contains it like any other throw from the view.
    virtual ftxui::Component FilterableMenuModal(
        std::function<std::vector<MenuRow>(const std::string& filter)> build_rows,
        const FilterableMenuSpec& spec, FilterableMenuCallbacks callbacks,
        const Theme& theme) const = 0;

    // A form over a config schema (SchemaFormState::describe). `source` is
    // read on every render and event: cheap (a throw: as build_rows's). The component implements
    // EscapeAware -- its inline editor wants Escape while it is open.
    virtual ftxui::Component SchemaForm(std::function<SchemaFormState()> source,
                                        SchemaFormCallbacks callbacks,
                                        const Theme& theme) const = 0;

    // A titled modal window: `rows` scroll within the screen's height,
    // `pinned` stays visible below them (details, the last outcome), and
    // `footer` -- the key hints -- is pinned last. Empty parts are omitted.
    // `accent`: whether the user is being asked something (ModalAccent).
    virtual ftxui::Element ModalFrame(const Theme& theme, const std::string& title,
                                      ftxui::Elements rows, ftxui::Elements pinned,
                                      const std::string& footer, ModalAccent accent) const = 0;

    // A divider between sections of a modal's body.
    virtual ftxui::Element ModalRule(const Theme& theme) const = 0;

    // A model chooser that fetches the list itself through `spec.fetch`,
    // on the caller's worker (`spec.post`); ctrl+r refreshes discovery.
    virtual ftxui::Component ModelSelector(ModelSelectorSpec spec,
                                           ModelSelectorCallbacks callbacks,
                                           const Theme& theme) const = 0;

    // The filterable, paged list or tree over `model` (never null), embedded
    // in a panel: navigation only, no text field -- the prompt stays the one
    // input.
    // A header row shows the filters' controls (each toggle's chip, each
    // drop-down's choice, the finder's text when one is set); the rows below
    // are virtualized (only those in view are rendered). Keys: the
    // list.* actions, the filters' own; Tab moves to the header's controls
    // and Space flips or opens one. A printable key it has no use for, and
    // Escape, it declines -- the host hands the keyboard back to the prompt,
    // the key with it. Pumps the model before every render and event.
    virtual ftxui::Component ListView(std::shared_ptr<ListModel> model, ListViewSpec spec,
                                      ListViewCallbacks callbacks, const Theme& theme) const = 0;

    // The same list in a modal window that takes text while it is open: the
    // free-text filter is typed here (Backspace, ctrl+u), Tab moves to the
    // other controls, Enter chooses (on_select), Escape clears the text and
    // then closes (on_close). Share the model with the embedded list and the
    // two show one state.
    virtual ftxui::Component ListFinder(std::shared_ptr<ListModel> model, ListViewSpec spec,
                                        ListViewCallbacks callbacks, const Theme& theme) const = 0;
};

}  // namespace minimal::client::plugins
