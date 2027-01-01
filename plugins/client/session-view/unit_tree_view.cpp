#include "unit_tree_view.hpp"

#include <map>
#include <utility>
#include <vector>

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/widget_types.hpp"

namespace minimal::session_view {

namespace {

using client::ListRow;

// An action's keys: keybindings.json's, or without a resolver its default.
class ActionMatcher {
public:
    ActionMatcher(const plugins::ActionKeys* keys, const std::vector<plugins::DeclaredAction>& actions)
        : keys_(keys) {
        for (const auto& action : actions) {
            defaults_[action.id] = {client::ParseKeySpec(action.default_key), action.default_key};
        }
    }
    bool Is(std::string_view action, const ftxui::Event& event) const {
        if (keys_ != nullptr) return keys_->Matches(action, event);
        const auto it = defaults_.find(std::string(action));
        if (it == defaults_.end()) return false;
        for (const auto& candidate : it->second.events) {
            if (candidate == event) return true;
        }
        return false;
    }
    std::string KeyFor(std::string_view action) const {
        if (keys_ != nullptr) return keys_->KeyFor(action);
        const auto it = defaults_.find(std::string(action));
        return it == defaults_.end() ? std::string() : it->second.spec;
    }

private:
    struct Default {
        std::vector<ftxui::Event> events;
        std::string spec;
    };
    const plugins::ActionKeys* keys_;
    std::map<std::string, Default> defaults_;
};

// The kit's list in the side column, following the focused unit, with the
// tree's own verbs on the cursor's run before the list sees the key.
class TreePanel final : public ftxui::ComponentBase {
public:
    TreePanel(std::shared_ptr<UnitTree> tree, ftxui::Component inner, UnitTreeSeams seams)
        : tree_(std::move(tree)), inner_(std::move(inner)), seams_(seams),
          keys_(seams.keys, TreeActions()) {
        Add(inner_);
    }

    ftxui::Element OnRender() override {
        Follow();
        return inner_->Render();
    }

    bool OnEvent(ftxui::Event event) override {
        Follow();
        if (event.is_mouse()) {
            // A click may move the cursor off the run a question is about:
            // the question goes (a wheel or a move changes nothing).
            // A wheel tick reports Pressed too: only a button is a click.
            const auto button = event.mouse().button;
            const bool wheel = button == ftxui::Mouse::WheelUp || button == ftxui::Mouse::WheelDown ||
                               button == ftxui::Mouse::WheelLeft ||
                               button == ftxui::Mouse::WheelRight;
            if (event.mouse().motion == ftxui::Mouse::Pressed && !wheel) Settle();
            return inner_->OnEvent(std::move(event));
        }
        // The verbs need a host to ask; without one their keys are the
        // list's like any other.
        if (seams_.actions != nullptr) {
            if (keys_.Is(kPopOutAction, event)) {
                PopOut();
                return true;
            }
            if (keys_.Is(kStopAction, event)) {
                Stop();
                return true;
            }
            if (keys_.Is(kTerminateAction, event)) {
                Terminate();
                return true;
            }
        }
        // Any other key answers a pending question "no", and Escape does
        // only that (the next one gives the keyboard back).
        const bool asking = !confirm_.empty();
        Settle();
        if (asking && event == ftxui::Event::Escape) return true;
        return inner_->OnEvent(std::move(event));
    }

    bool Focusable() const override { return true; }

private:
    // The focused unit, and a question asked of another unit's run dropped:
    // a tab switch (a click on the tab bar, a key the host took first) never
    // reaches this panel's keys, so its second press must not land on the
    // old question.
    void Follow() {
        tree_->FollowFocus();
        if (!confirm_.empty() && tree_->Scope().unit_id != confirm_unit_) Settle();
    }

    // No question pending, no note left over.
    void Settle() {
        confirm_.clear();
        confirm_unit_.clear();
        tree_->SetNote("");
    }

    const MemberItem* Cursor() const {
        const ListRow* row = tree_->tree()->SelectedRow();
        if (row == nullptr) return nullptr;
        const auto* item = client::ListItem<MemberItem>(*row);
        return item != nullptr && item->kind == MemberItem::Kind::Member ? item : nullptr;
    }

    // Notes lead with what happened, the title after: the column is 30
    // wide, and the line is cut at its edge.

    void PopOut() {
        Settle();
        const MemberItem* item = Cursor();
        if (item == nullptr) return;
        if (item->root) {
            tree_->SetNote("this tab is that session");
            return;
        }
        seams_.actions->PopOut(item->session_id);
    }

    // A run its launcher's process started answers to its own client.
    bool Refused(const MemberItem& item) {
        if (!item.run) return false;
        tree_->SetNote("its own client stops a run");
        return true;
    }

    void Stop() {
        Settle();
        const MemberItem* item = Cursor();
        if (item == nullptr || Refused(*item)) return;
        if (item->live != MemberLive::kRunning && item->live != MemberLive::kWaiting) {
            tree_->SetNote("not running: " + item->title);
            return;
        }
        tree_->SetNote("stopping " + item->title);
        seams_.actions->StopMember(item->session_id);
    }

    void Terminate() {
        const std::string asked = confirm_;
        Settle();
        const MemberItem* item = Cursor();
        if (item == nullptr || Refused(*item)) return;
        if (item->live == MemberLive::kStored) {
            tree_->SetNote("ended already: " + item->title);
            return;
        }
        if (asked != item->session_id) {
            // Asked first: it ends the run and every run it owns.
            confirm_ = item->session_id;
            confirm_unit_ = tree_->Scope().unit_id;
            const std::string key = keys_.KeyFor(kTerminateAction);
            tree_->SetNote((key.empty() ? std::string("again") : key + " again") + ": end " +
                           item->title + (item->root ? " and its runs" : "") + " · esc: no");
            return;
        }
        tree_->SetNote("ending " + item->title);
        seams_.actions->TerminateMember(item->session_id);
    }

    std::shared_ptr<UnitTree> tree_;
    ftxui::Component inner_;
    UnitTreeSeams seams_;
    ActionMatcher keys_;
    std::string confirm_;   // the run a terminate waits on a second press for
    std::string confirm_unit_;   // the unit it was asked in
};

// The kit's finder, following the focused unit; Escape-aware on its behalf
// (the modal host asks the root whether the finder wants the key).
class FinderPanel final : public ftxui::ComponentBase, public client::EscapeAware {
public:
    FinderPanel(std::shared_ptr<UnitTree> tree, ftxui::Component inner)
        : tree_(std::move(tree)), inner_(std::move(inner)) {
        Add(inner_);
    }
    ftxui::Element OnRender() override {
        tree_->FollowFocus();
        return inner_->Render();
    }
    bool OnEvent(ftxui::Event event) override {
        tree_->FollowFocus();
        return inner_->OnEvent(std::move(event));
    }
    bool Focusable() const override { return true; }
    bool WantsEscape() const override {
        const auto* aware = dynamic_cast<const client::EscapeAware*>(inner_.get());
        return aware != nullptr && aware->WantsEscape();
    }

private:
    std::shared_ptr<UnitTree> tree_;
    ftxui::Component inner_;
};

}  // namespace

// --- the tree ------------------------------------------------------------------

UnitTreeView::UnitTreeView(std::shared_ptr<UnitTree> tree, UnitTreeSeams seams)
    : tree_(std::move(tree)), seams_(seams),
      spec_{kTreeViewId, "members", plugins::ViewPlacement::Side, "alt+s"} {
    spec_.actions = TreeActions();
}

ftxui::Component UnitTreeView::component() {
    // Built on first ask: the kit's slot is filled only once every plugin
    // has registered.
    if (component_ != nullptr) return component_;
    plugins::ListViewCallbacks callbacks;
    callbacks.on_select = [tree = tree_](const ListRow& row) { tree->Select(row); };
    if (seams_.ui != nullptr) {
        callbacks.on_find = [ui = seams_.ui] { ui->ShowView(kFinderViewId); };
    }
    component_ = ftxui::Make<TreePanel>(
        tree_, seams_.widgets->ListView(tree_->tree(), tree_->TreeSpec(theme_, seams_.keys),
                                        std::move(callbacks), theme_),
        seams_);
    return component_;
}

// --- the finder ----------------------------------------------------------------

MemberFinderView::MemberFinderView(std::shared_ptr<UnitTree> tree, UnitTreeSeams seams)
    : tree_(std::move(tree)), seams_(seams),
      spec_{kFinderViewId, "find a run", plugins::ViewPlacement::Modal, "alt+/"} {
    spec_.actions = FinderActions();
}

void MemberFinderView::OnShow() const {
    tree_->FollowFocus();   // the focused unit's list, before its text is cleared
    tree_->finder()->SetText("");
}

ftxui::Component MemberFinderView::component() {
    if (component_ != nullptr) return component_;
    plugins::ListViewCallbacks callbacks;
    plugins::HostUi* ui = seams_.ui;
    callbacks.on_select = [tree = tree_, ui](const ListRow& row) {
        tree->Select(row);
        // The tree's cursor follows the jump, for the next move from there.
        tree->tree()->SelectId(row.id);
        if (ui != nullptr) ui->CloseView(kFinderViewId);
    };
    callbacks.on_close = [ui] {
        if (ui != nullptr) ui->CloseView(kFinderViewId);
    };
    component_ = ftxui::Make<FinderPanel>(
        tree_, seams_.widgets->ListFinder(tree_->finder(), tree_->FinderSpec(theme_, seams_.keys),
                                          std::move(callbacks), theme_));
    return component_;
}

// --- opening on its own ----------------------------------------------------------

bool UnitTreeAutoOpen::Focused(const std::string& tab_id) const {
    for (const auto& tab : ui_->Activity()->tabs) {
        if (tab.tab_id == tab_id) return tab.focused;
    }
    return false;
}

void UnitTreeAutoOpen::Open(const std::string& tab_id) {
    focused_ = tab_id;   // opened only for the focused tab
    opened_.insert(tab_id);
    pending_.erase(tab_id);
    ui_->SetPanelVisible(kTreeViewId, true);
}

void UnitTreeAutoOpen::OnUnitMembers(const plugins::TabInfo& tab, int sessions) {
    if (sessions < 2) {
        pending_.erase(tab.tab_id);   // shrank back before it was looked at
        return;
    }
    if (opened_.count(tab.tab_id) != 0) return;
    if (Focused(tab.tab_id)) {
        Open(tab.tab_id);
    } else {
        pending_.insert(tab.tab_id);
    }
}

void UnitTreeAutoOpen::OnFocusChanged(const plugins::TabInfo& focused) {
    focused_ = focused.tab_id;
    if (pending_.count(focused.tab_id) != 0) Open(focused.tab_id);
}

void UnitTreeAutoOpen::OnTabClosed(const plugins::TabInfo& tab) {
    const bool opened_for_it = opened_.erase(tab.tab_id) != 0;
    pending_.erase(tab.tab_id);
    // Heard before the focus moves on (the host reports the close first):
    // the tab that had the focus is the one that went.
    if (!opened_for_it || tab.tab_id != focused_) return;
    const plugins::TabActivity* landed = nullptr;
    for (const auto& other : ui_->Activity()->tabs) {
        if (other.focused && other.tab_id != tab.tab_id) landed = &other;
    }
    if (landed == nullptr || landed->members == 0) ui_->SetPanelVisible(kTreeViewId, false);
}

}  // namespace minimal::session_view
