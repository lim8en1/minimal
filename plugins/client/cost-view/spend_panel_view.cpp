#include "spend_panel_view.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include <ftxui/component/event.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "policy.hpp"

namespace minimal::client::cost_view {

namespace {

constexpr std::string_view kPeriodAction = "cost.panel.period";
constexpr std::string_view kScopeAction = "cost.panel.scope";

// The panel's own keys, and the list widget's scroll keys as every list view
// declares them (one rebinding moves them everywhere).
std::vector<plugins::DeclaredAction> PanelActions() {
    std::vector<plugins::DeclaredAction> actions{
        {std::string(kPeriodAction), "tab", "spend: the next period (hour, day, week, month)"},
        {std::string(kScopeAction), "p", "spend: every session / this project"}};
    for (auto& action : ListActions()) {
        if (action.id == kListUp || action.id == kListDown || action.id == kListPageUp ||
            action.id == kListPageDown || action.id == kListFirst || action.id == kListLast) {
            actions.push_back(std::move(action));
        }
    }
    return actions;
}

constexpr char kStatePeriodKey[] = "period";
constexpr char kStateScopeKey[] = "scope";
constexpr char kScopeProject[] = "project";
constexpr char kScopeAll[] = "all";

}  // namespace

SpendPanelView::SpendPanelView(std::shared_ptr<SpendFeed> feed, plugins::HostUi* ui,
                               const plugins::ActionKeys* keys)
    : feed_(std::move(feed)), ui_(ui), keys_(keys),
      spec_{"cost.panel", "spend", plugins::ViewPlacement::Panel, "alt+u", "", PanelActions()} {
    auto body = ftxui::Renderer([this] { return RenderBody(); });
    // They reach here only while the panel holds focus.
    component_ = ftxui::CatchEvent(std::move(body),
                                   [this](const ftxui::Event& event) { return OnEvent(event); });
}

bool SpendPanelView::Is(std::string_view action, const ftxui::Event& event) const {
    if (keys_ != nullptr) return keys_->Matches(action, event);
    for (const auto& declared : spec_.actions) {
        if (declared.id != action) continue;
        for (const auto& key : ParseKeySpec(declared.default_key)) {
            if (key == event) return true;
        }
    }
    return false;
}

std::string SpendPanelView::KeyName(std::string_view action) const {
    if (keys_ != nullptr) return keys_->KeyFor(action);
    for (const auto& declared : spec_.actions) {
        if (declared.id == action) return declared.default_key;
    }
    return {};
}

bool SpendPanelView::OnEvent(const ftxui::Event& event) {
    // The period cycles hour -> day -> week -> month and the scope flips,
    // each from the newest bucket. Every other event falls through -- the
    // scope's key too when there is no project to scope to.
    if (Is(kPeriodAction, event)) {
        *period_ = NextSpendPeriod(*period_);
    } else if (Is(kScopeAction, event) && !feed_->project().empty()) {
        *scope_ = *scope_ == SpendScope::kAll ? SpendScope::kProject : SpendScope::kAll;
    } else {
        // The bucket list scrolls, by a row or a page, toward older buckets.
        const int last = std::max(0, bucket_count_ - 1);
        if (Is(kListFirst, event)) {
            scroll_ = 0;
        } else if (Is(kListLast, event)) {
            scroll_ = last;
        } else if (Is(kListUp, event)) {
            scroll_ = std::max(0, scroll_ - 1);
        } else if (Is(kListDown, event)) {
            scroll_ = std::min(last, scroll_ + 1);
        } else if (Is(kListPageUp, event)) {
            scroll_ = std::max(0, scroll_ - kSpendPageRows);
        } else if (Is(kListPageDown, event)) {
            scroll_ = std::min(last, scroll_ + kSpendPageRows);
        } else {
            return false;
        }
        return true;
    }
    scroll_ = 0;
    SaveChoices();
    return true;
}

const plugins::ViewSpec& SpendPanelView::spec() const { return spec_; }

ftxui::Component SpendPanelView::component() { return component_; }

void SpendPanelView::OnTheme(const Theme& theme) { theme_ = theme; }

void SpendPanelView::SaveChoices() const {
    if (ui_ == nullptr) return;
    (void)ui_->SaveState(nlohmann::json{
        {kStatePeriodKey, SpendPeriodName(*period_)},
        {kStateScopeKey, *scope_ == SpendScope::kProject ? kScopeProject : kScopeAll}});
}

void SpendPanelView::OnShow() const {
    if (!*restored_ && ui_ != nullptr) {
        const nlohmann::json state = ui_->LoadState();
        if (state.is_object()) {
            if (const auto period = ParseSpendPeriod(SafeValue<std::string>(state, kStatePeriodKey, ""))) {
                *period_ = *period;
            }
            // A kept project scope only applies while there is a project.
            if (SafeValue<std::string>(state, kStateScopeKey, "") == kScopeProject &&
                !feed_->project().empty()) {
                *scope_ = SpendScope::kProject;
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
    const bool project = *scope_ == SpendScope::kProject;
    const bool can_scope = !feed_->project().empty();
    // The scope is named only when narrowed: "every session" is the default
    // and a side panel has no width to spare.
    auto header = hbox({
        text(std::string(" spend · ") + (project ? "project · " : "") + "by " +
             SpendPeriodName(period)) |
            color(ColorFor("syntax_function")),
        text(" (" + KeyName(kPeriodAction) + ": period" +
             (can_scope ? " · " + KeyName(kScopeAction) + (project ? ": all" : ": project")
                        : std::string()) +
             ")") |
            color(ColorFor("system_message")),
    });

    const SpendFeed::View view = feed_->Get({period, *scope_});
    // The report falls due with no event to draw a frame: ask for one then.
    // Zero means a fetch is under way, and its landing asks for the frame.
    if (ui_ != nullptr && view.due_in.count() > 0) ui_->RequestRedrawAfter(view.due_in);

    Elements rows;
    // Which tree the figures cover -- the client's cwd may be a sub-directory
    // the operator did not think of as "the project". Above the fetch and
    // failure notices too, so the scope is never unlabelled. The server's
    // echo once a report is in: the directory it matched, symlinks resolved.
    if (project) {
        // A report with no echo was not scoped (a cost-tracker that predates
        // project scopes): its figures are every session's, and say so.
        const bool unscoped = view.snapshot != nullptr && view.snapshot->project.empty();
        const std::string shown = unscoped ? std::string("every session: the report was not scoped")
                                  : view.snapshot != nullptr ? view.snapshot->project
                                                             : feed_->project();
        rows.push_back(text(" " + shown) | color(ColorFor(unscoped ? "attention" : "muted")));
    }
    if (view.unavailable) {
        rows.push_back(text(" no project directory for this client") |
                       color(ColorFor("system_message")));
        return vbox({std::move(header), vbox(std::move(rows)) | flex});
    }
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
        total += " · " + std::to_string(snapshot.skipped_sessions) + " unreadable session(s) not counted";
    }
    if (snapshot.unplaced_sessions > 0) {
        total += " · " + std::to_string(snapshot.unplaced_sessions) + " unplaced session(s) not counted";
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
    // Newest first: the current bucket stays in view however short the panel,
    // until the list keys scroll toward older ones (the count above says how
    // many are newer than the first shown).
    bucket_count_ = static_cast<int>(count);
    scroll_ = std::clamp(scroll_, 0, std::max(0, bucket_count_ - 1));
    Elements buckets;
    if (scroll_ > 0) {
        buckets.push_back(text(" ↑ " + std::to_string(scroll_) + " newer") |
                          color(ColorFor("system_message")));
    }
    for (auto it = snapshot.buckets.rbegin() + scroll_; it != snapshot.buckets.rend(); ++it) {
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
