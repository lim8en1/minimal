#pragma once

// The unit's member tree as a side view (`unit.tree`) and its member finder
// as a modal (`unit.find`), over one UnitTree (unit_tree.hpp).
//
// The tree is for NAVIGATION ONLY -- the prompt stays the one place text is
// typed: ↑/↓ move, ←/→ fold, Enter shows the member in the tab, the status
// checkboxes and the preset drop-down sit in its header (one key each, Tab +
// Space, or a click), and `/` opens the finder, where the text is typed. Its
// own verbs act on the cursor's run: pop it out into a tab of its own, stop
// its turn, end it (asked twice). A printable key it has no use for, or
// Escape, hands the keyboard back to the prompt, the key with it.
//
// The panel opens on its own the first time the focused tab's unit gains a
// second session (client-plugins.d/session-view.json `auto_open_tree`) --
// without taking the keyboard.

#include <memory>
#include <set>
#include <string>

#include <ftxui/component/component.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "unit_tree.hpp"

namespace minimal::session_view {

// The seams both views use. `widgets` must not be null; `keys` may be (each
// action answers on its default), `actions` too (the verbs do nothing).
struct UnitTreeSeams {
    plugins::HostUi* ui = nullptr;
    plugins::HostActions* actions = nullptr;
    const plugins::WidgetKit* widgets = nullptr;
    const plugins::ActionKeys* keys = nullptr;
};

class UnitTreeView final : public plugins::View {
public:
    UnitTreeView(std::shared_ptr<UnitTree> tree, UnitTreeSeams seams);
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override;
    void OnTheme(const client::Theme& theme) override { theme_ = theme; }

private:
    std::shared_ptr<UnitTree> tree_;
    UnitTreeSeams seams_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    client::Theme theme_;
};

class MemberFinderView final : public plugins::View {
public:
    MemberFinderView(std::shared_ptr<UnitTree> tree, UnitTreeSeams seams);
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override;
    void OnTheme(const client::Theme& theme) override { theme_ = theme; }
    // A fresh search each time it opens: the text from the last jump is
    // spent (the checkboxes and the preset stay, per unit).
    void OnShow() const override;

private:
    std::shared_ptr<UnitTree> tree_;
    UnitTreeSeams seams_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    client::Theme theme_;
};

// Opens the tree beside a unit that has just grown past one session: once
// per tab (a tab the user closed it on stays closed), when that tab is
// focused -- at once, or when focus reaches it. Never takes the keyboard.
// Closes it again when the focused tab it opened for goes (closed, or
// detached with /detach-session) and the focus lands on a tab with no
// members: the tree would only say that tab has none.
class UnitTreeAutoOpen final : public plugins::Observer {
public:
    // `ui` must not be null.
    explicit UnitTreeAutoOpen(plugins::HostUi* ui) : ui_(ui) {}
    void OnUnitMembers(const plugins::TabInfo& tab, int sessions) override;
    void OnFocusChanged(const plugins::TabInfo& focused) override;
    void OnTabClosed(const plugins::TabInfo& tab) override;

private:
    bool Focused(const std::string& tab_id) const;
    void Open(const std::string& tab_id);

    plugins::HostUi* ui_;
    std::string focused_;             // the focused tab, as last heard
    std::set<std::string> opened_;    // tabs it opened for already
    std::set<std::string> pending_;   // grew while another tab had the focus
};

}  // namespace minimal::session_view
