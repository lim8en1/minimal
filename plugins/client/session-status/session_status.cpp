#include "session_status.hpp"
#include "policy.hpp"

#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/tool_status.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/count_format.hpp"
#include "minimal/common/units.hpp"

namespace minimal::session_status {

namespace {

// One segment: an id, where it sits, its priority and column cap, and how
// it reads the tab.
class Segment final : public plugins::StatusSegment {
public:
    using Fn = std::function<plugins::StatusValue(const plugins::TabStatus&)>;
    Segment(std::string_view id, std::optional<plugins::StatusPlacement> placement, int priority,
            std::size_t max_columns, Fn render)
        : id_(id),
          placement_(placement),
          priority_(priority),
          max_columns_(max_columns),
          render_(std::move(render)) {}

    std::string_view id() const override { return id_; }
    plugins::StatusValue Render(const plugins::TabStatus& focused) const override {
        return render_(focused);
    }
    std::optional<plugins::StatusPlacement> placement() const override { return placement_; }
    int priority() const override { return priority_; }
    std::size_t max_columns() const override { return max_columns_; }

private:
    std::string_view id_;
    std::optional<plugins::StatusPlacement> placement_;
    int priority_;
    std::size_t max_columns_;
    Fn render_;
};

constexpr plugins::StatusPlacement Left(int order) {
    return {plugins::StatusPlacement::Side::kLeft, order};
}
constexpr plugins::StatusPlacement Right(int order) {
    return {plugins::StatusPlacement::Side::kRight, order};
}

// A class's duration as the segment shows it: the largest whole unit
// ("7d", "12h", "90m"), "at end" for 0.
std::string RetentionSpan(std::int64_t seconds) {
    // NOLINTBEGIN(readability-magic-numbers) -- the calendar's units.
    constexpr std::int64_t kMinute = 60;
    constexpr std::int64_t kHour = 60 * kMinute;
    constexpr std::int64_t kDay = 24 * kHour;
    // NOLINTEND(readability-magic-numbers)
    if (seconds == 0) return "at end";
    // Days, never weeks: a class written "7d" reads back as "7d".
    for (const auto& [unit, suffix] :
         {std::pair{kDay, 'd'}, std::pair{kHour, 'h'}, std::pair{kMinute, 'm'}}) {
        if (seconds % unit == 0) return std::to_string(seconds / unit) + suffix;
    }
    return std::to_string(seconds / kMinute + 1) + "m";
}

// The desired-state rule for {model} / {agent}: the user's last choice
// shows, with the "→ " pending marker until the session confirms it -- on a
// sessionless tab there is nothing to converge into, so no marker (the
// create simply carries the choice).
std::string Staged(const plugins::TabStatus& tab, const std::string& effective,
                   const std::string& desired) {
    const std::string& value = desired.empty() ? effective : desired;
    if (value.empty()) return {};
    const bool pending = !tab.session_id.empty() && !desired.empty() && desired != effective;
    return (pending ? "→ " : "") + value;
}

}  // namespace

std::string FormatTokenUsage(std::int64_t used, std::int64_t max, bool estimated) {
    if (used < 0) used = 0;
    // An estimate says so: a counted figure is not the backend's report.
    const std::string count = (estimated ? "~" : "") + common::CompactCount(used);
    if (max <= 0) return count + " tok";
    return count + "/" + common::CompactCount(max) + " · " +
           std::to_string(common::AsPercent(used, max)) + "%";
}

std::string PermissionModeSegmentValue(const std::string& applied, const std::string& desired,
                                       bool has_session) {
    if (desired.empty() || !has_session || desired == applied) return applied;
    return "→ " + desired;
}

std::string WithHiddenRowsSuffix(std::string activity) {
    constexpr std::string_view kSeparator = " · ";
    constexpr std::string_view kSuffix = "earlier rows hidden";
    if (activity.size() >= kSuffix.size() &&
        activity.compare(activity.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        return activity;  // already suffixed -- never double-append
    }
    if (activity.empty()) return std::string(kSuffix);
    activity += kSeparator;
    activity += kSuffix;
    return activity;
}

plugins::StatusValue ModelMetadataSegmentValue(const plugins::ModelCatalogStatus& catalog) {
    if (catalog.fetches.empty()) return {};
    return plugins::StatusValue{"fetching model metadata", "muted"};
}

std::vector<std::unique_ptr<plugins::StatusSegment>> MakeSegments(const plugins::HostUi* ui) {
    using plugins::StatusValue;
    using plugins::TabStatus;
    std::vector<std::unique_ptr<plugins::StatusSegment>> out;
    const auto add = [&out](std::string_view id, std::optional<plugins::StatusPlacement> placement,
                            int priority, std::size_t cap, Segment::Fn fn) {
        out.push_back(std::make_unique<Segment>(id, placement, priority, cap, std::move(fn)));
    };

    // The server is fetching what the model list and the sessions' limits
    // are built from: a window may change when it lands. Not the tab's
    // state, the server's -- shown whichever tab has focus.
    add("model_metadata", Right(kModelMetadataOrder), kModelMetadataPriority, 0,
        [ui](const TabStatus&) {
            return ui != nullptr ? ModelMetadataSegmentValue(ui->ModelCatalog()) : StatusValue{};
        });

    add("version", Left(kVersionOrder), kVersionPriority, 0,
        [](const TabStatus&) { return StatusValue{std::string(common::Version()), ""}; });

    // A name, not a figure: cut short where the bar needs it (so is {member}).
    add("session", Left(kSessionOrder), kSessionPriority, client::kStatusSessionColumnCap, [](const TabStatus& tab) {
        if (!tab.focused) return StatusValue{};
        // A server-given name: a newline in it would make the one-row bar two.
        std::string name = client::StripControlChars(tab.display_name);
        // Unnamed: the unit's top as its tab reads, a member below it as
        // the breadcrumb names it -- its live title, else its id.
        if (name.empty() && tab.member_path.size() > 1) {
            const plugins::MemberCrumb& shown = tab.member_path.back();
            name = client::StripControlChars(shown.title);
            if (name.empty()) {
                name = client::StripControlChars(shown.session_id.substr(0, kMemberIdChars));
            }
        }
        if (name.empty()) name = plugins::kUnnamedSessionLabel;
        return StatusValue{std::move(name), ""};
    });

    // A tab opened on a session another client drives: watched, until the
    // first input here takes part.
    add("watching", Left(kWatchingOrder), kWatchingPriority, 0, [](const TabStatus& tab) {
        return tab.focused && tab.watching ? StatusValue{"watching", ""} : StatusValue{};
    });

    // Tinted as the window fills.
    add("tokens", Left(kTokensOrder), kTokensPriority, 0, [](const TabStatus& tab) {
        if (!tab.focused || tab.tokens_used <= 0) return StatusValue{};
        std::string role;
        if (tab.context_window > 0) {
            const std::int64_t percent = common::AsPercent(tab.tokens_used, tab.context_window);
            if (percent >= kContextErrorPercent) {
                role = "error";
            } else if (percent >= kContextAttentionPercent) {
                role = "attention";
            }
        }
        return StatusValue{
            FormatTokenUsage(tab.tokens_used, tab.context_window, tab.tokens_estimated), role};
    });

    add("model", Right(kModelOrder), kModelPriority, 0, [](const TabStatus& tab) {
        return StatusValue{tab.focused ? Staged(tab, tab.model, tab.desired_model) : "", ""};
    });
    add("agent", Right(kAgentOrder), kAgentPriority, 0, [](const TabStatus& tab) {
        return StatusValue{
            tab.focused ? Staged(tab, tab.agent_preset, tab.desired_agent_preset) : "", ""};
    });

    // bypass runs every tool unasked: the one mode that must never look like
    // the others. Colored by the DISPLAYED mode, so a pending bypass is red
    // already -- it is about to be true -- and a sessionless tab, which shows
    // the applied mode, is tinted by that one.
    add("permission_mode", Right(kPermissionModeOrder), kPermissionModePriority, 0, [](const TabStatus& tab) {
        if (!tab.focused) return StatusValue{};
        const std::string value = PermissionModeSegmentValue(
            tab.permission_mode, tab.desired_permission_mode, !tab.session_id.empty());
        const bool shows_desired = value != tab.permission_mode;
        const std::string& shown = shows_desired ? tab.desired_permission_mode : tab.permission_mode;
        return StatusValue{value, !value.empty() && shown == "bypass" ? "error" : ""};
    });

    // "The agent is suspended" is exactly what the user must notice before
    // wondering why nothing is happening.
    add("paused", Right(kPausedOrder), kPausedPriority, 0, [](const TabStatus& tab) {
        return tab.focused && tab.paused ? StatusValue{"paused", "attention"} : StatusValue{};
    });

    // How long the session's transcript is kept, unless forever: "runs · 7d",
    // "scratch · at end". Nothing for keep -- the default for a session a
    // person started, and nothing to act on.
    add("retention", Right(kRetentionOrder), kRetentionPriority, 0, [](const TabStatus& tab) {
        if (!tab.focused || tab.retention_class.empty()) return StatusValue{};
        if (tab.retention_unknown) {
            return StatusValue{tab.retention_class + " · ?", "attention"};
        }
        if (tab.retention_seconds < 0) return StatusValue{};
        return StatusValue{tab.retention_class + " · " + RetentionSpan(tab.retention_seconds), ""};
    });

    add("activity", Left(kActivityOrder), kActivityPriority, 0, [](const TabStatus& tab) {
        if (!tab.focused) return StatusValue{};
        StatusValue value;
        // Busy states lead with the tab bar's spinner: with one tab open the
        // bar is hidden, and a static "thinking…" alone cannot say the turn
        // is still alive.
        if (tab.state == "thinking") {
            value = {client::SpinnerFrame() + " thinking…", "thinking"};
        } else if (tab.state == "working") {
            value = {client::SpinnerFrame() + " " +
                         (tab.running_tool.empty()
                              ? "working…"
                              // A tool's name is a plugin's: a newline in
                              // it made the one-row bar two.
                              : "running " + client::StripControlChars(tab.running_tool) + "…"),
                     "working"};
        } else if (tab.state == "waiting") {
            value = {"waiting", "attention"};
        } else if (tab.state == "error") {
            value = {"error", "error"};
        } else if (tab.state == "done") {
            // The session itself ended. With one tab the bar (and its ✓) is
            // hidden, and an empty segment would read as idle -- a session
            // that will never answer again. Tinted like the bar's ✓.
            value = {"ended", "system_message"};
        }
        // The interrupt press is never silent: until the turn actually ends.
        if (tab.cancel_requested) value = {"cancelling…", "attention"};
        if (tab.live_view_truncated) value.text = WithHiddenRowsSuffix(value.text);
        return value;
    });

    // What the rest of the tab's unit is doing, once it has members: with one
    // tab open the bar (and its `!`) is hidden, and a member waiting on the
    // user three levels down is exactly what must not go unseen.
    add("members", Left(kMembersOrder), kMembersPriority, 0, [](const TabStatus& tab) {
        return MembersSegmentValue(tab);
    });
    // Where the shown member sits, beside {session}'s name for it: the
    // sessions above it in its unit. Nothing while the chat shows the root.
    add("member", Left(kMemberOrder), kMemberPriority, client::kStatusSessionColumnCap,
        [](const TabStatus& tab) { return StatusValue{MemberSegmentText(tab), ""}; });
    return out;
}

plugins::StatusValue MembersSegmentValue(const plugins::TabStatus& tab) {
    const auto& counts = tab.unit_counts;
    if (!tab.focused || counts.total < 2) return {};
    std::string text = std::to_string(counts.total) + " in unit";
    std::string role;
    if (counts.running > 0) text += " · " + std::to_string(counts.running) + " running";
    if (counts.waiting > 0) {
        text += " · " + std::to_string(counts.waiting) + " waiting";
        role = "attention";
    }
    if (counts.failed > 0) {
        text += " · " + std::to_string(counts.failed) + " failed";
        if (role.empty()) role = "error";
    }
    return {std::move(text), std::move(role)};
}

std::string MemberSegmentText(const plugins::TabStatus& tab) {
    if (!tab.focused || tab.member_path.size() < 2) return {};
    const auto label = [](const plugins::MemberCrumb& crumb) {
        std::string title = client::StripControlChars(crumb.title);
        return title.empty() ? client::StripControlChars(crumb.session_id.substr(0, kMemberIdChars))
                             : title;
    };
    // The unit's top reads as its tab does until it is named -- by what it
    // shows: a title of nothing but controls is no name.
    const auto top = [](const plugins::MemberCrumb& crumb) {
        std::string title = client::StripControlChars(crumb.title);
        return title.empty() ? std::string(plugins::kUnnamedSessionLabel) : title;
    };
    // The root and the launcher, the ones between elided. The launcher is
    // the nearest -- the one that matters -- so a long root name gives way
    // to it: the segment's cap cut the end, and the launcher went first.
    const std::size_t launcher = tab.member_path.size() - 2;
    std::string tail;
    if (launcher > 1) tail += " › …";
    if (launcher > 0) tail += " › " + label(tab.member_path[launcher]);
    constexpr std::string_view kLead = "in ";
    std::string root = top(tab.member_path.front());
    const std::size_t fixed = kLead.size() + client::Utf8ColumnWidth(tail);
    if (fixed + client::Utf8ColumnWidth(root) > client::kStatusSessionColumnCap) {
        const std::size_t room = client::kStatusSessionColumnCap > fixed + kMemberRootMinColumns
                                     ? client::kStatusSessionColumnCap - fixed
                                     : kMemberRootMinColumns;
        root = client::TruncateUtf8Columns(root, room);
    }
    return std::string(kLead) + root + tail;
}

}  // namespace minimal::session_status
