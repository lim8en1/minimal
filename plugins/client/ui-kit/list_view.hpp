#pragma once

// The kit's list widget (widgets.hpp WidgetKit::ListView / ListFinder): the
// look and the keys over the SDK's ListModel (sdk/list_model.hpp), which
// owns the paging, the folding and the remembered state.
//
// EMBEDDED (a panel): navigation only. A header row carries the filters'
// controls; Tab walks them, Space flips a chip or opens a drop-down, ↑/↓ or
// Escape go back to the rows. A printable key the list has no use for, and
// Escape on the rows, are declined: the host gives the keyboard back to the
// prompt, with the key.
//
// FINDER (a modal): the same list under a text field that takes every
// printable key while it has the focus; the controls are a Tab away.

#include <memory>

#include <ftxui/component/component.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/widgets.hpp"

namespace minimal::client::ui_kit {

ftxui::Component MakeListView(std::shared_ptr<ListModel> model, plugins::ListViewSpec spec,
                              plugins::ListViewCallbacks callbacks, const Theme& theme);

ftxui::Component MakeListFinder(std::shared_ptr<ListModel> model, plugins::ListViewSpec spec,
                                plugins::ListViewCallbacks callbacks, const Theme& theme);

}  // namespace minimal::client::ui_kit
