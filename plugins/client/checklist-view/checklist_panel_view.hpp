#pragma once

// The checklist view: one toggleable side view (ViewPlacement::Side, the
// frame's left column) with TWO surfaces over
// the shared feed's cache -- FOCUSED (the current tab's tasklist) and SUMMARY
// (one line per open tab with tasks, display names from the focus seam). Tab
// flips surfaces; the view is strictly read-only (the model owns checklist
// mutations via the tool).

#include <chrono>
#include <map>
#include <memory>
#include <string>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "checklist_feed.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "policy.hpp"

namespace minimal::checklist_view {

using minimal::client::Theme;

class ChecklistPanelView final : public plugins::View {
public:
    // `unavailable_after`: how long a session may stay unfetched before the
    // view says the server is not answering (kUnavailableAfter).
    // `ui` may be null: "fetching…" then turns into "not answering" only on
    // a frame something else causes.
    ChecklistPanelView(std::shared_ptr<ChecklistFeed> feed, plugins::FocusProvider* focus,
                       plugins::HostUi* ui,
                       std::chrono::milliseconds unavailable_after = kUnavailableAfter);

    const plugins::ViewSpec& spec() const override;
    ftxui::Component component() override;
    void OnTheme(const Theme& theme) override;

private:
    enum class Mode { Focused, Summary };

    ftxui::Color ColorFor(const char* role) const;
    ftxui::Element StatusGlyph(const Item& item) const;
    ftxui::Element StaleMarker() const;
    ftxui::Element Unfetched(const std::string& session_id) const;
    // Ends the waits that are over, each frame: a closed tab's, and an
    // answered session's (focused or not).
    void SettleWaits() const;
    ftxui::Element FocusedSurface() const;
    ftxui::Element SummarySurface() const;
    ftxui::Element RenderBody() const;

    std::shared_ptr<ChecklistFeed> feed_;
    plugins::FocusProvider* focus_;
    plugins::HostUi* ui_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    Mode mode_ = Mode::Focused;
    std::chrono::milliseconds unavailable_after_;
    // Since when each unanswered session has waited (Unfetched): its own
    // wait, kept across visits to other tabs and ended by its answer -- a
    // later "unknown" (evicted, refetched) is a fresh wait. Open tabs' only
    // (SettleWaits).
    mutable std::map<std::string, std::chrono::steady_clock::time_point> waiting_since_;
    Theme theme_;  // pushed once via OnTheme; an unpushed theme colors Default
};

}  // namespace minimal::checklist_view
