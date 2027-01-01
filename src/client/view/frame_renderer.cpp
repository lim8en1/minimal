#include "minimal/client/view/frame_renderer.hpp"
#include "minimal/client/view/tab_activity.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <string_view>

#include "minimal/client/keybinding_dispatch.hpp"
#include "minimal/client/view/chat_frame.hpp"
#include "minimal/client/view/status_bar.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/common/units.hpp"

#include <ftxui/screen/terminal.hpp>

namespace minimal::client {

namespace {

// What every panel adds to its content height: the chrome built in Render.
constexpr int kPanelChromeRows = 3;   // NOLINT(readability-magic-numbers): border top + bottom, title strip

// The rows `element` asks for. Measured before the frame's own layout pass so
// the panel budget can count the rows that are not the tab body.
int RowsOf(const ftxui::Element& element) {
    element->ComputeRequirement();
    return element->requirement().min_y;
}

}  // namespace

// A SESSIONLESS tab renders too: it has a name ("new session") and any staged
// /agent //model choices, lacking only the server-side metadata, which fills
// in at ConnectSlot.
plugins::TabStatus FocusedTabStatus(const std::string& focused,
                                    const std::vector<AppState::TabSnapshot>& tabs,
                                    const SessionState::Snapshot& details) {
    plugins::TabStatus status;
    if (focused.empty()) return status;
    status.focused = true;
    status.session_id = details.session_id;
    status.display_name = details.display_name;
    status.tokens_used = details.context_tokens;
    status.tokens_estimated = details.tokens_estimated;
    status.context_window = details.context_window_tokens;
    status.model = details.model;
    status.desired_model = details.desired_model;
    status.agent_preset = details.agent_preset;
    status.desired_agent_preset = details.desired_agent_preset;
    status.permission_mode = details.permission_mode;
    status.desired_permission_mode = details.desired_permission_mode;
    status.paused = details.paused;
    status.retention_class = details.retention_class;
    status.retention_seconds = details.retention_seconds;
    status.retention_unknown = details.retention_unknown;
    status.cancel_requested = details.cancel_requested;
    status.live_view_truncated = details.live_view_truncated;
    // The first call to start that still runs, not necessarily the one that
    // finishes first (parallel dispatch): orientation, not a live ticker.
    // The shown member's own calls: the tab row's carry the unit's, and a
    // child waiting on its model read "running spawn_subagent" -- its
    // parent's call.
    status.running_tool = RunningToolName(details.tools, details.running_command);
    for (const auto& tab : tabs) {
        if (tab.tab_id != focused) continue;
        status.state = StateWord(tab.state);
        status.watching = tab.watching;
        status.member_path = MemberPathOf(tab.members, tab.session_id);
        for (const auto& row : tab.members) {
            // A run its launcher's process started is not this unit's work.
            if (!row.run) ++status.unit_counts.total;
        }
        status.unit_counts.running = tab.members_running;
        status.unit_counts.waiting = tab.members_waiting;
        status.unit_counts.failed = tab.members_failed;
        break;
    }
    return status;
}

FrameRenderer::FrameRenderer(Dependencies deps) : deps_(std::move(deps)) {}

void FrameRenderer::NotePluginThrow(int& throws, std::string_view kind, std::string_view name,
                                    std::string_view error) {
    const std::string what =
        name.empty() ? std::string(kind) : std::string(kind) + " '" + std::string(name) + "'";
    if (++throws >= kMaxPluginThrows) {
        common::DefaultLogger().error("{} threw {} times in a row ({}); disabled for this session",
                                      what, kMaxPluginThrows, error);
        throws = -1;
    } else if (throws == 1) {
        common::DefaultLogger().error("{} threw: {}", what, error);
    }
}

ftxui::Elements FrameRenderer::RenderStartViews(const std::string& session_id) {
    using namespace ftxui;
    Elements out;
    for (const auto& view : deps_.start_view_registry.All()) {
        GuardPluginCall(view.get(), "start view", view->spec().id, [&] {
            // A null Element is "nothing to draw": decorated, it crashed.
            if (Element drawn = view->Render(session_id, deps_.theme)) {
                out.push_back(std::move(drawn) | center);
            }
        });
    }
    return out;
}

ftxui::Element FrameRenderer::Render() {
    using namespace ftxui;

    // LIGHT only: the tab bar and the status lookups below need
    // name/state/tool-name, never buffered tool output (a plugin that does --
    // the tools panel -- reads HostUi::Activity, cached on change).
    const auto tabs = deps_.app.GetAllTabs(/*include_tool_output=*/false);

    // The snapshot (and everything derived from it) was taken by
    // TabMaintenance::Run() on this loop iteration's event, BEFORE Render --
    // never here: this method must stay side-effect-free and non-blocking
    // with respect to RPC/network work. deps_.focused_details is
    // TabMaintenance's cached output.

    // Below this, the tab bar and notice line drop out entirely so the
    // editor and status bar (kept out of ftxui's flex-shrink set below)
    // always keep their rows instead of the vbox shrink pass squeezing a
    // fixed-size row to 0/negative height and drawing the next row on top of
    // it.
    const ftxui::Dimensions terminal = deps_.terminal_size();
    const int term_height = terminal.dimy;
    const bool space_critical = term_height > 0 && term_height < kCriticalTerminalHeight;

    // Every docked view is drawn or not afresh each frame; the mouse goes
    // only to the ones that were (PluginViewEntry::drawn).
    for (auto& entry : deps_.plugin_views) entry.drawn = false;

    // The side view's place, decided first: whether it is docked sets the
    // width of everything beside it, which the editor and a start view fit
    // their text to (HostUi::MainColumns) as they render. One is visible at
    // a time (ShowPluginView).
    plugins::PluginViewEntry* side = nullptr;
    for (auto& entry : deps_.plugin_views) {
        if (entry.view->spec().placement == plugins::ViewPlacement::Side && entry.visible &&
            entry.component != nullptr) {
            side = &entry;
            break;
        }
    }
    SideLayout side_layout{.main_columns = terminal.dimx};
    if (side != nullptr) side_layout = LayOutSide(terminal.dimx, deps_.side_width, side->focused);
    if (deps_.main_columns) deps_.main_columns(side_layout.main_columns);

    // The frame is the tab bar, then the main column -- the tab body, the
    // notices, the panels and the editor, with a side view beside them --
    // then the status bar.
    Element tab_bar_row;
    Elements rows;   // the main column
    // Rows that are not the tab body (tab bar, notices, editor, status bar):
    // what the panels' height budget is taken from.
    int fixed_rows = 0;
    // The bar decides when it has something to say (the bundled one hides
    // for a lone tab with no other members); core only takes the row away
    // when the terminal is too short. A throwing bar draws no row.
    tab_hits_.cells.clear();
    notice_hits_.close_drawn = false;
    if (const plugins::TabBar* bar = deps_.tab_bar_registry.get(); bar != nullptr && !space_critical) {
        plugins::TabBarModel model;
        // Without tool rows (TabBarModel's contract): this runs every render.
        for (const auto& tab : tabs) {
            model.tabs.push_back(ActivityOf(tab, /*with_tools=*/false));
        }
        Element row;
        if (GuardPluginCall(bar, "the tab bar", {},
                            [&] { row = bar->Render(model, deps_.theme, tab_hits_); }) &&
            row != nullptr) {
            fixed_rows += RowsOf(row);
            tab_bar_row = std::move(row);
        } else {
            tab_hits_.cells.clear();   // what it filled before failing was never drawn
        }
    }

    // Drawing notices is the notice line plugin's (render.hpp NoticeLine);
    // none registered, none drawn.
    const auto push_notices = [&](const plugins::NoticeLineModel& model) {
        const plugins::NoticeLine* line = deps_.notice_line_registry.get();
        if (line == nullptr || space_critical || (!model.persistent && !model.temporary)) return;
        Element notices;
        if (GuardPluginCall(line, "the notice line", {},
                            [&] { notices = line->Render(model, deps_.theme, notice_hits_); }) &&
            notices != nullptr) {
            fixed_rows += RowsOf(notices);
            rows.push_back(std::move(notices));
        } else {
            notice_hits_.close_drawn = false;   // not drawn: nothing to click
        }
    };

    const std::string& focused = deps_.focused;
    const SessionState::Snapshot& focused_details = deps_.focused_details;

    // The frame's DEEP copy: the FOCUSED tab only; nothing here renders
    // other tabs' heavy data.
    if (!focused_details.session_id.empty() || !focused.empty()) {
        const auto& snap = focused_details;
        // find(), not operator[]: Render() is documented side-effect-free, and
        // operator[] would default-create a TabUi for any focused id Maintain
        // has not seen yet -- a silent mutation of shared state from the
        // render path.
        //
        // No entry yet (a frame that raced TabMaintenance's first pass over
        // this tab): the body is blank for that frame, but the panels, the
        // editor and the status bar still paint -- returning early blanked
        // the whole screen, the user's draft included.
        const auto ui_it = deps_.tab_ui.find(deps_.focused_view);
        TabUi* ui = ui_it == deps_.tab_ui.end() ? nullptr : &ui_it->second;

        {
            // A FRESH session -- nothing persisted, nothing streaming, no
            // earlier pages -- renders the start-view banner in the tab
            // body instead of an empty transcript. has_earlier_messages
            // keeps a resumed session from flashing the banner during the
            // async scrollback window before its first page applies.
            //
            // pending_user_text/busy keep the banner off too: a FRESH session
            // mid-turn -- especially a tool-calling turn whose model has not
            // emitted any text yet -- still has things to show (the echoed
            // prompt, live tool rows), and the banner hid exactly those
            // (submit -> banner until the first text delta). live_segments
            // too: a thinking- or tool-only live turn has no streaming text,
            // and its rows outlast the busy state until its page lands.
            const bool turn_busy = snap.state == SessionStateKind::Thinking ||
                                   snap.state == SessionStateKind::Working ||
                                   snap.state == SessionStateKind::Waiting;
            const bool fresh_session =
                (!snap.scrollback_page || snap.scrollback_page->empty()) &&
                !snap.has_streaming_text && snap.live_segments.empty() &&
                !snap.has_earlier_messages &&
                snap.pending_user_text.empty() && !turn_busy &&
                snap.command_runs.empty();   // a failed command's rows are content
            // Start views are SESSION-keyed like the status segments (a
            // checklist/cost view caches per session) -- the frame's focused
            // handle is a TAB id, so the snapshot's session id goes out
            // (empty = no tab / sessionless). Passing the tab id used to
            // make plugin start views read the wrong cache key.
            Elements start =
                fresh_session ? RenderStartViews(focused_details.session_id) : Elements{};
            if (!start.empty()) {
                for (auto& element : start) rows.push_back(std::move(element) | flex);
            } else if (ui == nullptr) {
                rows.push_back(filler());
            } else {
                // ui.chat is normally built by TabMaintenance::Maintain, but a
                // frame can reach a tab that pass skipped (it raced a closing
                // tab, or the tab is sessionless): built here too.
                if (!ui->chat && deps_.ensure_chat_pane) deps_.ensure_chat_pane(deps_.focused_view, *ui);
                // Plugin code on the frame: a throw shows an error line for
                // this tab, never ends the TUI.
                Element body;
                if (ui->chat != nullptr &&
                    GuardPluginCall(ui->chat.get(), "the chat view", {},
                                    [&] { body = ui->chat->Render(deps_.focused_frame); }) &&
                    body != nullptr) {
                    rows.push_back(std::move(body) | flex);
                } else {
                    rows.push_back(text(" the chat view failed to draw this tab") |
                                   color(deps_.theme.ColorFor("error")) | flex);
                }
            }
        }

        // The notice lines: the focused tab's latest /-command outcome or
        // client-side error, routed by its CommandDisplay mode
        // (EXTENSIBILITY §4.4). NEVER a chat row -- that is a type-level
        // property of CommandNotice. VIEW side-effects ran in TabMaintenance::
        // HandleNotice, once per notice; here a View notice renders nothing
        // (the view it opened is the surface). Two slots: the PERSISTENT
        // notice (a failure, held until the user closes it) and the
        // temporary one (counting down in TickNotice); a persistent notice's
        // temporary copy is not offered twice.
        plugins::NoticeLineModel model;
        model.persistent = snap.persistent_notice;
        if (snap.latest_notice.has_value() && !snap.latest_notice->persistent &&
            snap.latest_notice->display != v1::COMMAND_DISPLAY_VIEW &&
            snap.latest_notice->display != v1::COMMAND_DISPLAY_SILENT) {
            model.temporary = snap.latest_notice;
        }
        push_notices(model);
    } else {
        Elements start = RenderStartViews("");
        if (start.empty()) {
            // session.picker unbound (""): name the command instead of a key.
            const std::string opener = deps_.session_picker_hint.empty()
                                           ? std::string("/sessions")
                                           : deps_.session_picker_hint;
            rows.push_back(vbox({text("minimal") | bold,
                                 text(opener +
                                      " opens the session picker; typing starts a session") |
                                     Muted(deps_.theme)}) |
                           center | flex);
        } else {
            for (auto& element : start) rows.push_back(std::move(element) | flex);
        }
        // No tab to carry it: the tab-less screen's own notice (AppNotice).
        plugins::NoticeLineModel model;
        model.temporary = deps_.app.CurrentAppNotice();
        push_notices(model);
    }

    // Status bar: every value is a registered segment's (session-status ships
    // the usual ones), each handed the focused tab's state, computed once.
    // Render runs on the render thread at ~20 Hz -- the provider contract
    // (cheap, never blocking) is stated on the interface; a THROW is
    // contained (that segment renders nothing for this frame), never fatal.
    const plugins::TabStatus status = FocusedTabStatus(focused, tabs, focused_details);
    std::map<std::string, std::string> values;
    std::map<std::string, ftxui::Color> emphasis;
    StatusLayout layout;
    const auto& segments = deps_.status_registry.All();
    for (std::size_t i = 0; i < segments.size(); ++i) {
        const auto& segment = segments[i];
        // The value lands under the SURFACE id -- what the composed bar and
        // ui.json's status_segments name.
        const std::string& id = deps_.status_registry.surfaces()[i];
        if (!deps_.status_ids_in_format.count(id)) continue;   // not shown: not asked
        // Every plugin call first, then the commit: one that threw after
        // Render left its value shown without its priority or cap.
        GuardPluginCall(segment.get(), "status segment", id, [&] {
            plugins::StatusValue value = segment->Render(status);
            const int priority = segment->priority();
            const std::size_t cap = segment->max_columns();
            if (!value.role.empty()) emphasis[id] = deps_.theme.ColorFor(value.role);
            values[id] = std::move(value.text);
            layout.priorities[id] = priority;
            if (cap > 0) layout.caps[id] = cap;
        });
    }
    Element status_bar = RenderStatusBar(deps_.status_format, values, deps_.theme,
                                         terminal.dimx, emphasis, layout);
    const int status_rows = RowsOf(status_bar);

    // The side view's body, BEFORE the editor, from the rows between the tab
    // bar and the status bar.
    Element side_column;
    if (side != nullptr && side_layout.mode != SideLayout::Mode::kHidden) {
        const int top_rows = tab_bar_row != nullptr ? RowsOf(tab_bar_row) : 0;
        const int side_rows = term_height > 0
                                  ? term_height - top_rows - status_rows - kPanelChromeRows
                                  : deps_.panel_height;
        Element body;
        if (side_rows >= 1) {
            if (deps_.panel_rows) deps_.panel_rows(side_rows);
            // A throw leaves `body` null: not drawn this frame, like a panel.
            GuardPluginCall(side->view, "plugin view", side->surface_id,
                            [&] { body = side->component->Render(); });
            if (deps_.panel_rows) deps_.panel_rows(0);
        }
        if (body != nullptr) {
            side->drawn = true;
            side_column = ViewChrome(*side, std::move(body) | yframe | vscroll_indicator | flex) |
                          size(WIDTH, EQUAL, side_layout.columns);
        } else {
            // Nothing beside the rest after all: the editor gets the width
            // back (the body above already wrapped at the narrower one, for
            // this frame). A view that could not draw -- it threw, or the
            // terminal has no rows for it -- does not keep the keyboard
            // either: keys sent to a view nobody sees are lost, and one
            // disabled after repeated throws would hold them for good.
            side_layout = SideLayout{.main_columns = terminal.dimx};
            if (deps_.main_columns) deps_.main_columns(side_layout.main_columns);
            side->focused = false;
        }
    }

    Element editor = deps_.editor->Render();
    fixed_rows += RowsOf(editor) + status_rows;

    // The panels' height comes out of what the terminal has left, not out of
    // panel_height alone: each panel capped independently let two open
    // panels on a 24-row terminal take 30 rows and squeeze the chat body --
    // the only flex row -- to nothing. The tab body keeps kMinChatBodyRows;
    // the rest is split evenly, and a panel that would not get one row of
    // content is not drawn this frame (unfocused ones go first: the focused
    // one is where the keys land).
    // The visible plugin panels, sized BEFORE their contents render: a panel
    // reads its rows (HostUi::PanelRows) while it renders, so a list in it
    // draws what fits -- its header in view -- instead of overflowing and
    // being scrolled by the frame.
    std::vector<plugins::PluginViewEntry*> shown;
    for (auto& entry : deps_.plugin_views) {
        // A view whose component() factory returned null without throwing
        // (bootstrap's own guard only catches a THROWING component()) would
        // otherwise dereference a null Component below -- a segfault, not a
        // catchable exception.
        if (entry.view->spec().placement == plugins::ViewPlacement::Panel && entry.visible &&
            entry.component != nullptr) {
            shown.push_back(&entry);
        }
    }
    int content_cap = deps_.panel_height;
    if (term_height > 0 && !shown.empty()) {
        const int room = term_height - fixed_rows - kMinChatBodyRows;
        const auto share = [&] {
            return room / static_cast<int>(shown.size()) - kPanelChromeRows;
        };
        while (!shown.empty() && share() < 1) {
            auto drop = std::find_if(shown.rbegin(), shown.rend(),
                                     [](const plugins::PluginViewEntry* entry) {
                                         return !entry->focused;
                                     });
            shown.erase(drop != shown.rend() ? std::next(drop).base() : std::prev(shown.end()));
        }
        if (!shown.empty()) content_cap = std::min(content_cap, share());
    }

    // Their contents. A throwing view is hidden for the frame that threw
    // (never fatal), like the status segments above.
    struct Panel {
        plugins::PluginViewEntry* entry;
        Element body;
    };
    std::vector<Panel> panels;
    if (deps_.panel_rows) deps_.panel_rows(content_cap);
    for (auto* entry : shown) {
        Element body;
        if (!GuardPluginCall(entry->view, "plugin view", entry->surface_id,
                             [&] { body = entry->component->Render(); })) {
            continue;
        }
        panels.push_back({entry, std::move(body)});
    }
    if (deps_.panel_rows) deps_.panel_rows(0);
    // A focused panel left out of this frame -- no room for it, or it could
    // not draw -- gives the keyboard back to the prompt, as the side view
    // does: keys sent to a panel nobody sees are lost.
    for (auto& entry : deps_.plugin_views) {
        if (entry.view->spec().placement != plugins::ViewPlacement::Panel || !entry.focused) {
            continue;
        }
        const bool drawn = std::any_of(panels.begin(), panels.end(),
                                       [&entry](const Panel& panel) { return panel.entry == &entry; });
        if (!drawn) entry.focused = false;
    }

    // Plugin PANEL views (the tools panel is one), above the editor. Events
    // reach the FOCUSED one through the frame's CatchEvent (see with_keys and
    // keybinding_dispatch.cpp); here focus is presentation only (ViewChrome).
    for (auto& [entry, body] : panels) {
        // vscroll_indicator: every scrollable yframe region shows where
        // it is (the built-in tools panel had one; panels moved to plugins
        // lost it).
        entry->drawn = true;
        rows.push_back(ViewChrome(*entry, std::move(body) | yframe | vscroll_indicator |
                                              size(HEIGHT, LESS_THAN, content_cap)));
    }

    rows.push_back(std::move(editor));

    Element main_column = vbox(std::move(rows));
    switch (side_layout.mode) {
        case SideLayout::Mode::kDocked:
            main_column = hbox({std::move(side_column), std::move(main_column) | flex});
            break;
        case SideLayout::Mode::kOverlay:
            // Over the chat's left edge: clear_under blanks the cells under
            // the side view, or the conversation showed through its padding.
            main_column = dbox({std::move(main_column),
                                hbox({std::move(side_column) | clear_under, filler()})});
            break;
        case SideLayout::Mode::kHidden:
            break;
    }
    Elements frame;
    if (tab_bar_row != nullptr) frame.push_back(std::move(tab_bar_row));
    frame.push_back(std::move(main_column) | flex);
    frame.push_back(std::move(status_bar));
    return vbox(std::move(frame));
}

ftxui::Element FrameRenderer::ViewChrome(plugins::PluginViewEntry& entry,
                                         ftxui::Element body) const {
    using namespace ftxui;
    // EVERY docked view gets the same chrome -- a title strip inside a
    // border -- so focusing one never shifts the layout (the border used to
    // appear only on focus: two rows and two columns of jump) and an
    // unfocused one still says which plugin it is. Focus is the border's
    // color and the title's weight; unfocused content is muted. The title
    // rides INSIDE the border, so a panel's height cap bounds content only
    // and the chrome is a constant kPanelChromeRows.
    Element title =
        text(" " + entry.view->spec().title + " ") | bgcolor(deps_.theme.ColorFor("status_bar_bg"));
    if (entry.focused) {
        title = std::move(title) | bold;
    } else {
        body = std::move(body) | Muted(deps_.theme);
    }
    // Where it landed, for the mouse (PluginViewEntry::box): the entry
    // outlives the element.
    return vbox({std::move(title), std::move(body)}) |
           borderStyled(deps_.theme.ColorFor(entry.focused ? "border_focused" : "border_unfocused")) |
           reflect(entry.box);
}

SideLayout LayOutSide(int terminal_columns, int width, bool focused) {
    if (terminal_columns <= 0) return {SideLayout::Mode::kDocked, width, 0};
    if (terminal_columns >= kSidePanelOverlayBelowColumns &&
        terminal_columns - width >= kMinMainColumnsBesideSide) {
        return {SideLayout::Mode::kDocked, width, terminal_columns - width};
    }
    if (!focused) return {SideLayout::Mode::kHidden, 0, terminal_columns};
    return {SideLayout::Mode::kOverlay, std::min(width, terminal_columns), terminal_columns};
}

}  // namespace minimal::client
