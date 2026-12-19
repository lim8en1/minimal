#pragma once

// The spend panel (`cost.panel`, default binding alt+u): every session's
// spend by local hour / day / ISO week / month, over SpendFeed. A summary
// line (today, this week, this month), then one row per bucket -- newest
// first, so the current one stays in view however short the panel -- with a
// bar proportional to the window's largest bucket. Tab, while the panel has
// focus, cycles the period (tasks-view's and checklist-view's key); `p`
// switches between every session and this client's project tree (when the
// host knows the project). Both choices are kept across restarts in the
// plugin's state (HostUi::SaveState).

#include <memory>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "spend_feed.hpp"

namespace minimal::client::cost_view {

using minimal::client::Theme;

class SpendPanelView final : public plugins::View {
public:
    // `ui` may be null: no refresh frames, no remembered period.
    SpendPanelView(std::shared_ptr<SpendFeed> feed, plugins::HostUi* ui);

    const plugins::ViewSpec& spec() const override;
    ftxui::Component component() override;
    void OnTheme(const Theme& theme) override;
    // The panel opening: a fresh report, and the period kept last time.
    void OnShow() const override;

    SpendPeriod period() const { return *period_; }
    SpendScope scope() const { return *scope_; }

private:
    ftxui::Color ColorFor(const char* role) const;
    ftxui::Element RenderBody() const;
    void SaveChoices() const;

    std::shared_ptr<SpendFeed> feed_;
    plugins::HostUi* ui_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    // Behind pointers: OnShow() is const (the host's dispatch surface) and
    // restores the kept period and scope.
    std::shared_ptr<SpendPeriod> period_ = std::make_shared<SpendPeriod>(SpendPeriod::kDay);
    std::shared_ptr<SpendScope> scope_ = std::make_shared<SpendScope>(SpendScope::kAll);
    std::shared_ptr<bool> restored_ = std::make_shared<bool>(false);
    Theme theme_;
};

}  // namespace minimal::client::cost_view
