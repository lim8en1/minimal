#include "minimal/client/view/tab_activity.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <utility>

#include "minimal/client/view/live_tool_row.hpp"

namespace minimal::client {

std::string RunningToolName(const std::vector<ToolExecutionState>& tools,
                            const std::string& running_command) {
    for (const auto& tool : tools) {
        // Unnamed, it is "tool", as its row says: "" read as nothing running.
        if (tool.started && !tool.is_background) {
            return tool.tool_name.empty() ? "tool" : tool.tool_name;
        }
    }
    return running_command;
}

const char* StateWord(SessionStateKind state) {
    switch (state) {
        case SessionStateKind::Thinking: return "thinking";
        case SessionStateKind::Working: return "working";
        case SessionStateKind::Waiting: return "waiting";
        case SessionStateKind::Error: return "error";
        case SessionStateKind::Done: return "done";
        case SessionStateKind::Idle: return "idle";
    }
    return "idle";
}

namespace {

// Everything a snapshot shows except the tool rows, which ToolsVersion covers.
std::uint64_t KeyOf(const AppState& app, const std::vector<AppState::TabSnapshot>& tabs) {
    std::uint64_t key = app.ToolsVersion();
    const auto mix = [&key](std::uint64_t value) {
        key ^= value + 0x9e3779b97f4a7c15ULL + (key << 6U) + (key >> 2U);  // NOLINT(readability-magic-numbers): boost::hash_combine
    };
    const std::hash<std::string> hash;
    mix(tabs.size());
    for (const auto& tab : tabs) {
        mix(hash(tab.tab_id));
        mix(hash(tab.display_name));
        mix(hash(tab.session_id));
        mix(static_cast<std::uint64_t>(tab.state));
        mix(static_cast<std::uint64_t>(tab.attention_glyph));
        mix((tab.is_focused ? 1U : 0U) | (tab.popped_out ? 2U : 0U) |
            (tab.unit_kind == UnitKind::kGroup ? 4U : 0U));
        mix(tab.watching ? 1U : 0U);
        mix(hash(tab.unit_id));
        mix(hash(tab.unit_title));
        // Every member as UnitMemberOf shows it (the counts derive from them).
        for (const auto& row : tab.members) {
            mix(hash(row.session_id));
            mix(hash(row.launched_by));
            mix(hash(row.title));
            mix(static_cast<std::uint64_t>(row.level));
            mix(static_cast<std::uint64_t>(row.state));
            mix((row.failed ? 1U : 0U) | (row.run ? 2U : 0U) | (row.attached ? 4U : 0U));
            mix(row.raised ? 1U : 0U);
        }
        mix(static_cast<std::uint64_t>(tab.members_running));
        mix(static_cast<std::uint64_t>(tab.members_waiting));
    }
    return key;
}


const char* MemberStateWord(MemberState state) {
    switch (state) {
        case MemberState::kIdle: return "idle";
        case MemberState::kRunning: return "running";
        case MemberState::kWaiting: return "waiting";
        case MemberState::kDone: return "done";
        case MemberState::kGone: return "gone";
        case MemberState::kUnknown: return "unknown";
    }
    return "unknown";
}

}  // namespace

plugins::UnitMember UnitMemberOf(const MemberRow& row) {
    plugins::UnitMember member;
    member.session_id = row.session_id;
    member.launched_by = row.launched_by;
    member.level = row.level;
    member.title = row.title;
    member.state = MemberStateWord(row.state);
    member.failed = row.failed;
    member.run = row.run;
    member.attached = row.attached;
    member.raised = row.raised;
    return member;
}

plugins::ToolActivity ToolActivityOf(const ToolExecutionState& tool) {
    plugins::ToolActivity out;
    out.name = LiveToolName(tool);
    out.summary = LiveToolSummary(tool);
    out.running = tool.started;
    out.failed = !tool.started && tool.is_error;
    out.started_at_unix_ms = tool.started_at_unix_ms.count();
    out.duration_ms = tool.started ? -1 : tool.duration.count();
    out.output = tool.buffered_output;
    out.tool_use_id = tool.tool_use_id;
    out.input = tool.input;
    return out;
}

plugins::TabActivity ActivityOf(const AppState::TabSnapshot& tab, bool with_tools) {
    plugins::TabActivity activity;
    activity.tab_id = tab.tab_id;
    activity.session_id = tab.session_id;
    activity.display_name = tab.unit_title;
    // The shown member, when it is not the unit's root (a session unit's
    // first row) -- a group's tab always shows one of its members.
    const bool shows_root = tab.unit_kind == UnitKind::kSession &&
                            (tab.members.empty() || tab.members.front().session_id == tab.session_id);
    if (!shows_root) activity.selected_title = tab.display_name;
    activity.state = StateWord(tab.state);
    activity.attention = tab.attention_glyph != '\0';
    activity.focused = tab.is_focused;
    activity.watching = tab.watching;
    activity.unit_kind = tab.unit_kind == UnitKind::kGroup ? "group" : "session";
    activity.unit_id = tab.unit_id;
    activity.popped_out = tab.popped_out;
    // The unit's own sessions (a run its launcher's process started is not
    // counted), less a session unit's root.
    const std::ptrdiff_t owned = std::count_if(tab.members.begin(), tab.members.end(),
                                               [](const MemberRow& row) { return !row.run; });
    const std::ptrdiff_t root_rows = tab.unit_kind == UnitKind::kSession && !tab.members.empty() &&
                                             !tab.members.front().run
                                         ? 1
                                         : 0;
    activity.members = static_cast<int>(std::max<std::ptrdiff_t>(owned - root_rows, 0));
    activity.members_running = tab.members_running;
    activity.members_waiting = tab.members_waiting;
    activity.unit_members.reserve(tab.members.size());
    for (const auto& row : tab.members) activity.unit_members.push_back(UnitMemberOf(row));
    if (with_tools) {
        for (const auto& tool : tab.tools) activity.tools.push_back(ToolActivityOf(tool));
    }
    return activity;
}

std::shared_ptr<const plugins::TabActivitySnapshot> TabActivityFeed::Get(const AppState& app) {
    const std::uint64_t ui_version = app.UiVersion();
    const std::uint64_t tools_version = app.ToolsVersion();
    if (last_ != nullptr && ui_version == seen_ui_version_ && tools_version == seen_tools_version_) {
        return last_;
    }
    seen_ui_version_ = ui_version;
    seen_tools_version_ = tools_version;
    const std::uint64_t key = KeyOf(app, app.GetAllTabs(/*include_tool_output=*/false));
    if (last_ != nullptr && key == key_) return last_;
    auto snapshot = std::make_shared<plugins::TabActivitySnapshot>();
    snapshot->version = last_ != nullptr ? last_->version + 1 : 1;
    for (const auto& tab : app.GetAllTabs(/*include_tool_output=*/true)) {
        snapshot->tabs.push_back(ActivityOf(tab));
    }
    key_ = key;
    last_ = std::move(snapshot);
    return last_;
}

}  // namespace minimal::client
