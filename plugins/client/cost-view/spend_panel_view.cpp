#include "spend_panel_view.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include <ftxui/component/event.hpp>
#include <nlohmann/json.hpp>

#include "policy.hpp"

namespace minimal::client::cost_view {

namespace {

constexpr char kStatePeriodKey[] = "period";

}  // namespace

SpendPanelView::SpendPanelView(std::shared_ptr<SpendFeed> feed, plugins::HostUi* ui)
    : feed_(std::move(feed)), ui_(ui),
      spec_{"cost.panel", "spend", plugins::ViewPlacement::Panel, "alt+u"} {
    auto body = ftxui::Renderer([this] { return RenderBody(); });
    // Tab cycles hour -> day -> week -> month; it reaches here only while the
    // panel holds focus. Every other event falls through.
    component_ = ftxui::CatchEvent(std::move(body), [this](const ftxui::Event& event) {
        if (event != ftxui::Event::Tab) return false;
        *period_ = NextSpendPeriod(*period_);
        if (ui_ != nullptr) {
            (void)ui_->SaveState(nlohmann::json{{kStatePeriodKey, SpendPeriodName(*period_)}});
        }
        return true;
    });
}

const plugins::ViewSpec& SpendPanelView::spec() const { return spec_; }

ftxui::Component SpendPanelView::component() { return component_; }

void SpendPanelView::OnTheme(const Theme& theme) { theme_ = theme; }

void SpendPanelView::OnShow() const {
    if (!*restored_ && ui_ != nullptr) {
        const nlohmann::json state = ui_->LoadState();
        if (state.is_object()) {
            if (const auto period = ParseSpendPeriod(SafeValue<std::string>(state, kStatePeriodKey, ""))) {
                *period_ = *period;
            }
        }
    }
    *restored_ = true;
    feed_->Refresh();
}

ftxui::Color SpendPanelView::ColorFor(const char* role) const { return theme_.ColorFor(role); }

ftxui::Element SpendPanelView::RenderBody() const {
    using namespace ftxui;
    const SpendPeriod period = *period_;
    auto header = hbox({
        text(std::string(" spend · by ") + SpendPeriodName(period)) |
            color(ColorFor("syntax_function")),
        text(" (tab: hour/day/week/month)") | color(ColorFor("system_message")),
    });

    const SpendFeed::View view = feed_->Get(period);
    // The report falls due with no event to draw a frame: ask for one then.
    // Zero means a fetch is under way, and its landing asks for the frame.
    if (ui_ != nullptr && view.due_in.count() > 0) ui_->RequestRedrawAfter(view.due_in);

    Elements rows;
    if (view.snapshot == nullptr) {
        rows.push_back(view.failed
                           ? text(" cost-tracker unavailable; retrying") | color(ColorFor("error"))
                           : text(" fetching…") | color(ColorFor("system_message")));
        return vbox({std::move(header), vbox(std::move(rows)) | flex});
    }
    const SpendSnapshot& snapshot = *view.snapshot;
    if (view.stale) rows.push_back(text(" (stale; retrying)") | color(ColorFor("error")));

    // The summary and the window's total sit above the list, so neither
    // scrolls away.
    const std::string summary = FormatSpendSummary(snapshot);
    if (!summary.empty()) rows.push_back(text(" " + summary) | color(ColorFor("assistant_message")));
    const std::size_t count = snapshot.buckets.size();
    std::string total = " last " + std::to_string(count) + " " + SpendPeriodName(period) +
                        (count == 1 ? "" : "s") + ": " +
                        (snapshot.total.turns <= 0 ? FormatCost(0.0)
                                                   : FormatSpendCost(snapshot.total)) +
                        " · " + std::to_string(snapshot.total.turns) + " turn(s)";
    if (snapshot.total.unpriced_turns > 0) {
        total += " (" + std::to_string(snapshot.total.unpriced_turns) + " unpriced)";
    }
    if (snapshot.skipped_sessions > 0) {
        total += " · " + std::to_string(snapshot.skipped_sessions) + " unreadable session(s)";
    }
    rows.push_back(text(total) | color(ColorFor("system_message")));

    // Column widths from the content: every label of one period has the same
    // shape, but the cost column grows with the money.
    double max_cost = 0.0;
    std::size_t label_width = 0;
    std::size_t cost_width = 0;
    for (const auto& bucket : snapshot.buckets) {
        max_cost = std::max(max_cost, bucket.cost);
        label_width = std::max(label_width, bucket.label.size());
        cost_width = std::max(cost_width, FormatSpendCost(bucket).size());
    }
    // Newest first: the current bucket stays in view however short the panel.
    Elements buckets;
    for (auto it = snapshot.buckets.rbegin(); it != snapshot.buckets.rend(); ++it) {
        const bool empty = it->turns <= 0;
        const Decorator dim = color(ColorFor(empty ? "muted" : "system_message"));
        const Decorator cost_style = empty ? dim : Decorator(nothing);
        buckets.push_back(hbox({
            text(" "),
            text(it->label) | dim | size(WIDTH, EQUAL, static_cast<int>(label_width)),
            text(" "),
            text(SpendBar(it->cost, max_cost, kSpendBarWidth)) |
                color(ColorFor("assistant_message")) | size(WIDTH, EQUAL, kSpendBarWidth),
            text(" "),
            text(FormatSpendCost(*it)) | cost_style | align_right |
                size(WIDTH, EQUAL, static_cast<int>(cost_width)),
        }));
    }
    rows.push_back(vbox(std::move(buckets)) | vscroll_indicator | yframe | flex);
    return vbox({std::move(header), vbox(std::move(rows)) | flex});
}

}  // namespace minimal::client::cost_view
