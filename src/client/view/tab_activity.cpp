#include "minimal/client/view/tab_activity.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <utility>

#include "minimal/client/view/live_tool_row.hpp"

namespace minimal::client {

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
        if (!tab.members.empty()) mix(hash(tab.members.front().session_id));
        mix(hash(tab.unit_title));
        for (const auto& row : tab.members) mix(row.run ? 1U : 2U);   // the counts ActivityOf derives
        mix(static_cast<std::uint64_t>(tab.members_running));
        mix(static_cast<std::uint64_t>(tab.members_waiting));
    }
    return key;
}


}  // namespace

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
    activity.unit_kind = tab.unit_kind == UnitKind::kGroup ? "group" : "session";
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
