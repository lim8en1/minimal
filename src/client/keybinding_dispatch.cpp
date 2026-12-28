#include "minimal/client/keybinding_dispatch.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <array>
#include <optional>
#include <set>
#include <string>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::client {

std::string NextRootGroup(const std::vector<AppState::TabSnapshot>& tabs,
                          const std::string& focused, bool forward) {
    std::vector<const AppState::TabSnapshot*> roots;
    for (const auto& tab : tabs) {
        if (!tab.is_subagent) roots.push_back(&tab);
    }
    if (roots.empty()) return "";

    // Where the cycle stands: the focused root, or a focused subagent's own
    // group root. Defaulting to index 0 made an unmatched `focused` behave as
    // if the FIRST root were focused -- forward skipped it, and from a
    // subagent the "next group" was the first root's neighbour, wherever
    // the subagent's own group sat.
    std::optional<std::size_t> at;
    for (const auto& tab : tabs) {
        if (tab.tab_id != focused) continue;
        for (std::size_t i = 0; i < roots.size(); ++i) {
            if (roots[i]->root_ordinal == tab.root_ordinal) at = i;
        }
        break;
    }
    if (!at) return forward ? roots.front()->tab_id : roots.back()->tab_id;
    return roots[(*at + (forward ? 1 : roots.size() - 1)) % roots.size()]->tab_id;
}

// --- Tab-bar filter (see the header for the contract) ------------------------

std::vector<AppState::TabSnapshot> FilterTabs(const std::vector<AppState::TabSnapshot>& tabs,
                                              TabFilter filter, const std::string& focused) {
    if (filter == TabFilter::All) return tabs;
    if (filter == TabFilter::Group) {
        // The focused tab's group only. An unknown focused handle falls back
        // to everything -- see the header.
        std::optional<int64_t> group;
        for (const auto& tab : tabs) {
            if (tab.tab_id == focused) {
                group = tab.root_ordinal;
                break;
            }
        }
        if (!group.has_value()) return tabs;
        std::vector<AppState::TabSnapshot> out;
        for (const auto& tab : tabs) {
            if (tab.root_ordinal == *group) out.push_back(tab);
        }
        return out;
    }
    // Agents: roots only.
    std::vector<AppState::TabSnapshot> out;
    for (const auto& tab : tabs) {
        if (!tab.is_subagent) out.push_back(tab);
    }
    return out;
}

std::string ResolveGroupRoot(const std::vector<AppState::TabSnapshot>& tabs,
                             const std::string& focused) {
    std::optional<int64_t> group;
    for (const auto& tab : tabs) {
        if (tab.tab_id == focused) {
            group = tab.root_ordinal;
            break;
        }
    }
    if (!group.has_value()) return "";
    // The group's first non-subagent tab is its root (render order puts the
    // root before its children), so a focused ROOT resolves to itself here.
    for (const auto& tab : tabs) {
        if (tab.root_ordinal == *group && !tab.is_subagent) return tab.tab_id;
    }
    return "";
}

std::string NextVisibleTab(const std::vector<AppState::TabSnapshot>& tabs, TabFilter filter,
                           const std::string& focused, bool forward) {
    const auto visible = FilterTabs(tabs, filter, focused);
    if (visible.empty()) return "";
    std::size_t idx = 0;
    bool found = false;
    for (std::size_t i = 0; i < visible.size(); ++i) {
        if (visible[i].tab_id == focused) {
            idx = i;
            found = true;
            break;
        }
    }
    // The old CycleFocus rule kept: nothing focused yet starts the cycle at
    // the first tab (forward) -- backward starts at the last.
    if (!found) return forward ? visible.front().tab_id : visible.back().tab_id;
    const std::size_t next =
        forward ? (idx + 1) % visible.size() : (idx + visible.size() - 1) % visible.size();
    return visible[next].tab_id;
}

TabFilterDecision ApplyTabFilterToggle(TabFilter current, TabFilter requested,
                                       const std::vector<AppState::TabSnapshot>& tabs,
                                       const std::string& focused) {
    TabFilterDecision d;
    d.filter = (requested == current) ? TabFilter::All : requested;
    if (d.filter == TabFilter::All) return d;   // unfiltering hides nothing

    // Only Agents can hide the focused tab (Group always contains it): land
    // focus on the group's root in the same press.
    if (d.filter == TabFilter::Agents) {
        bool focused_hidden = false;
        for (const auto& tab : tabs) {
            if (tab.tab_id == focused) {
                focused_hidden = tab.is_subagent;
                break;
            }
        }
        if (focused_hidden) d.focus_tab_id = ResolveGroupRoot(tabs, focused);
    }
    return d;
}

// --- Panel focus rules (see the header for the contract) ---------------------

v1::PermissionRunMode NextPermissionRunMode(const std::string& current) {
    if (current == "bypass") return v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
    if (current == "allow-only") return v1::PERMISSION_RUN_MODE_NORMAL;
    return v1::PERMISSION_RUN_MODE_BYPASS;
}

void NotifyShown(const plugins::View& view) {
    try {
        view.OnShow();
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("plugin view '{}' OnShow threw: {}",
                                     std::string(view.spec().id), error.what());
    } catch (...) {
        common::DefaultLogger().warn("plugin view '{}' OnShow threw",
                                     std::string(view.spec().id));
    }
}

void FocusPanelOnOpen(std::vector<plugins::PluginViewEntry>& views,
                      plugins::PluginViewEntry& entry) {
    for (auto& other : views) other.focused = false;
    entry.focused = true;
}

void FocusPanelOnClose(plugins::PluginViewEntry& entry) {
    // Back to the prompt, not to another panel: a focused panel holds every
    // key, so handing focus to one the user did not pick would swallow
    // their typing.
    entry.focused = false;
}

void ShowPluginView(std::vector<plugins::PluginViewEntry>& views,
                    plugins::PluginViewEntry& entry,
                    ftxui::Component& modal_slot, bool& show_modal, bool take_focus) {
    if (entry.view->spec().placement == plugins::ViewPlacement::Modal) {
        // Checked before anything changes: a modal that cannot open must not
        // close the one that is up.
        if (entry.component == nullptr) {
            common::DefaultLogger().warn("plugin view '{}' has no component; modal not opened",
                                         entry.surface_id);
            entry.visible = false;
            return;
        }
        for (auto& shown : views) {
            if (&shown != &entry &&
                shown.view->spec().placement == plugins::ViewPlacement::Modal) {
                shown.visible = false;
            }
        }
        entry.visible = true;
        modal_slot = entry.component;
        show_modal = true;
    } else {
        // The side column holds one side view: showing one hides the other,
        // the keyboard with it (back to the prompt unless this one takes it).
        if (entry.view->spec().placement == plugins::ViewPlacement::Side) {
            for (auto& shown : views) {
                if (&shown != &entry &&
                    shown.view->spec().placement == plugins::ViewPlacement::Side) {
                    shown.visible = false;
                    FocusPanelOnClose(shown);
                }
            }
        }
        entry.visible = true;
        // Already showing or not: asked for, it takes the keyboard (a
        // plugin's /-command on its open panel focuses it, as documented).
        if (take_focus) FocusPanelOnOpen(views, entry);
    }
    NotifyShown(*entry.view);
}

bool ApplyViewRequest(std::vector<plugins::PluginViewEntry>& views,
                      const plugins::ViewRequest& request, ftxui::Component& modal_slot,
                      bool& show_modal) {
    using Op = plugins::ViewRequest::Op;
    for (auto& entry : views) {
        // A plugin's own request names its view's canonical id; anything else
        // (a server view hint) names the surface the user sees, or the role a
        // view fills -- "sessions" reaches the session picker even after an
        // alias renamed it.
        const auto& spec = entry.view->spec();
        const bool addressed =
            request.plugin.empty()
                ? entry.surface_id == request.view_id ||
                      (!spec.role.empty() && spec.role == request.view_id)
                : entry.plugin == request.plugin && spec.id == request.view_id;
        if (!addressed) continue;
        // A side view takes the panel requests too: both are docked views.
        const bool is_panel = plugins::IsDocked(entry.view->spec().placement);
        const bool show = request.op == Op::kShow ||
                          (request.op == Op::kSetPanelVisible && request.visible);
        if (request.op == Op::kSetPanelVisible && !is_panel) return false;
        if (request.op == Op::kFocusPanel) {
            if (!is_panel || !entry.visible) return false;
            FocusPanelOnOpen(views, entry);
            return true;
        }
        if (show) {
            // SetPanelVisible (a panel appearing on its own) does not take
            // the keyboard from the prompt -- kFocusPanel does that. ShowView
            // (a plugin's /-command, the user asking for its UI) does.
            ShowPluginView(views, entry, modal_slot, show_modal,
                           /*take_focus=*/request.op == Op::kShow);
            return true;
        }
        // Close / hide.
        if (!entry.visible) return false;
        entry.visible = false;
        if (is_panel) {
            FocusPanelOnClose(entry);
        } else {
            show_modal = false;
        }
        return true;
    }
    return false;
}

void CyclePanelFocus(std::vector<plugins::PluginViewEntry>& views, bool forward) {
    // In screen order: the side view at the left first, then the panels top
    // to bottom.
    std::vector<plugins::PluginViewEntry*> visible;
    for (const auto placement : {plugins::ViewPlacement::Side, plugins::ViewPlacement::Panel}) {
        for (auto& entry : views) {
            if (entry.view->spec().placement == placement && entry.visible) {
                visible.push_back(&entry);
            }
        }
    }
    if (visible.empty()) return;

    // The prompt is a stop of its own, at index visible.size(): a focused
    // panel holds every key, so the cycle must lead back to typing.
    const std::size_t stops = visible.size() + 1;
    std::size_t current = visible.size();
    for (std::size_t i = 0; i < visible.size(); ++i) {
        if (visible[i]->focused) current = i;
    }
    const std::size_t next = (current + (forward ? 1 : stops - 1)) % stops;
    // EVERY flag clears, visible or not: focus is "at most one, period" -- a
    // panel that just became invisible must not carry a stale flag around
    // (the frame's chrome and the dispatch routing both read the flag).
    for (auto& entry : views) entry.focused = false;
    if (next < visible.size()) visible[next]->focused = true;
}

bool ClosePluginModal(std::vector<plugins::PluginViewEntry>& views,
                      std::shared_ptr<ftxui::Component>& modal_child_slot, bool& show_modal) {
    for (auto& entry : views) {
        if (entry.view->spec().placement == plugins::ViewPlacement::Modal && entry.visible) {
            // Mirrors HandleGlobalKey's own toggle-off exactly (entry.visible,
            // the slot reassignment, show_modal) -- see the header for why a
            // second, host-level closer is needed at all: FTXUI's Modal()
            // gives the shown modal exclusive input, so the toggle keybinding
            // below (routed through HandleGlobalKey, i.e. "main" in Modal()'s
            // terms) can never run again to close it.
            entry.visible = false;
            *modal_child_slot = entry.component;
            show_modal = false;
            return true;
        }
    }
    return false;
}

bool TabBusyForInterrupt(const bool turn_in_flight, const SessionStateKind state) {
    switch (state) {
        case SessionStateKind::Thinking:
        case SessionStateKind::Working:
        case SessionStateKind::Waiting:
            return true;
        default:
            // Idle (and Done/Error): only an armed turn-in-flight makes this
            // tab interruptible. Done/Error with the flag standing is the
            // ensure-session window -- a submit the server has not acked
            // with any wire event yet.
            return turn_in_flight;
    }
}

std::string NextAttentionTab(const std::vector<AppState::TabSnapshot>& tabs,
                             const std::string& focused) {
    std::size_t start = 0;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (tabs[i].tab_id == focused) {
            start = i;
            break;
        }
    }
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        const std::size_t idx = (start + 1 + i) % tabs.size();   // +1: skip current
        // The focused tab is never the answer: the wrap reached it last, and
        // "jump" to where you already are is the no-op the header rules out.
        if (tabs[idx].tab_id == focused) continue;
        if (tabs[idx].attention_glyph == '!') return tabs[idx].tab_id;
    }
    return "";
}

bool AnyWorkInFlight(const std::vector<AppState::TabSnapshot>& tabs,
                    const std::vector<std::string>& ids) {
    for (const auto& id : ids) {
        for (const auto& tab : tabs) {
            if (tab.tab_id != id) continue;
            // Same probe rule as TabBusyForInterrupt: a turn silent between
            // message stops is still live, and closing its tab must confirm
            // rather than terminate it silently.
            switch (tab.state) {
                case SessionStateKind::Thinking:
                case SessionStateKind::Working:
                case SessionStateKind::Waiting:
                    return true;
                default:
                    if (tab.turn_in_flight) return true;
                    break;
            }
            break;
        }
    }
    return false;
}

ResolvedKeymap ResolvedKeymap::Build(const Keybindings& keys) {
    ResolvedKeymap out;
    for (const auto& [action, key] : keys.all()) {
        // "" is the user unbinding the action on purpose (it also keeps a
        // plugin view's default off it): matches nothing, and no startup
        // warning calls it a mapping that failed.
        if (key.empty()) continue;
        auto events = ParseKeySpec(key);
        if (events.empty()) {
            out.unmapped_.emplace_back(action, key);
            continue;
        }
        out.table_.emplace(action, std::move(events));
    }
    return out;
}

bool ResolvedKeymap::Matches(std::string_view action, const ftxui::Event& event) const {
    // Transparent hash: no std::string materialized per probe.
    const auto it = table_.find(action);
    if (it == table_.end()) return false;   // never bound, or bound to an unparseable key
    for (const auto& candidate : it->second) {
        if (event == candidate) return true;
    }
    return false;
}

std::vector<std::string> TabsToClose(const std::vector<AppState::TabSnapshot>& tabs,
                                     const std::string& sid) {
    std::optional<int64_t> group;
    bool is_root = false;
    for (const auto& tab : tabs) {
        if (tab.tab_id == sid) {
            group = tab.root_ordinal;
            is_root = !tab.is_subagent;
        }
    }
    std::vector<std::string> staged;
    for (const auto& tab : tabs) {
        if (!is_root && tab.tab_id != sid) continue;
        if (is_root && group.has_value() && tab.root_ordinal != *group) continue;
        staged.push_back(tab.tab_id);
    }
    return staged;
}

namespace {

// Printable characters, never a control byte (an unbound ctrl+letter
// arrives as one) nor an ESC-prefixed chord, wherever in the event.
bool IsTypedText(const ftxui::Event& event) {
    if (!event.is_character()) return false;
    const std::string& typed = event.character();
    return !typed.empty() && std::none_of(typed.begin(), typed.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f;   // NOLINT(readability-magic-numbers): C0 controls, DEL
    });
}

// The panel or side view holding focus, if any (at most one -- see the
// focus rules).
plugins::PluginViewEntry* FocusedPanel(std::vector<plugins::PluginViewEntry>& views) {
    for (auto& entry : views) {
        if (plugins::IsDocked(entry.view->spec().placement) && entry.visible &&
            entry.focused) {
            return &entry;
        }
    }
    return nullptr;
}

// Offers `event` to a view's component. OnEvent is plugin code on the input
// path: a throw here propagated out of the event loop and std::terminate'd
// the TUI. Contained, the event counts as declined.
bool OfferToView(plugins::PluginViewEntry& entry, const ftxui::Event& event) {
    if (entry.component == nullptr) return false;
    try {
        return entry.component->OnEvent(event);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("plugin view '{}' threw on an event: {}", entry.surface_id,
                                     error.what());
    } catch (...) {
        common::DefaultLogger().warn("plugin view '{}' threw a non-standard exception on an event",
                                     entry.surface_id);
    }
    return false;
}

// INTERRUPT -- the interactive loop's missing verb. Escape and ctrl+c on
// a busy tab send CancelTurn; the server ends the turn with
// STOP_REASON_CANCELLED and answers any prompt it was parked on with a
// denial (pending.CancelAll), so a wedged prompt is interruptible too.
// Waiting counts as busy. Modals sit OUTERMOST in the stack, so while
// one is up it consumes these keys first (permission: esc = deny;
// confirmation: esc = a cancel option when offered) -- this branch only
// fires with no modal shown. The busy probe runs only when one of the
// two keys actually arrived, never per keystroke.
bool Interrupt(KeyContext& ctx, const ftxui::Event& event) {
    using ftxui::Event;
    const std::string& sid = ctx.focused;
    bool busy = false;
    if (!sid.empty()) {
        for (const auto& tab : ctx.app.GetAllTabs()) {
            if (tab.tab_id != sid) continue;
            // The probe outranks the display state: see
            // TabBusyForInterrupt. The old inline switch trusted the
            // state alone, so a turn silent between message stops read
            // as idle -- ESC did nothing and ctrl+c quit the app.
            busy = TabBusyForInterrupt(tab.turn_in_flight, tab.state);
            break;
        }
    }
    if (busy) {
        // Busy implies sessioned (a sessionless tab has no turn to be in
        // flight), so the SESSION-keyed cancel takes the focused tab's
        // session id, not its tab handle. EXCEPT the ensure-session
        // window: a submit on a sessionless tab arms turn_in_flight while
        // the single-flight create is still on the async RPC worker, so
        // busy with no session id is REACHABLE -- surface it on the tab's
        // notice line instead of silently eating the press (the old
        // shape: consumed, no hint, no effect, no explanation).
        const std::string session = ctx.app.FocusedSessionId();
        if (!session.empty()) {
            ctx.app.SendCancel(session);
        } else {
            ctx.app.TabNotice(sid, "cannot cancel: this tab has no attached session yet");
        }
        return true;
    }
    // Idle ctrl+c means quit: the universal exit reflex, otherwise DEAD
    // (raw mode -- no SIGINT ever reaches this process). Idle Escape used
    // to fall through to the editor, which has no use for it either --
    // dismissing a lingering notice line (a stale "/theme x" confirmation,
    // an old /cost table) gives it a job, matching the same "Escape
    // closes the innermost transient thing" ladder the modals already
    // follow. Only consumed when there WAS a notice to drop: with
    // nothing to do, the key still falls through unchanged.
    if (event == Event::CtrlC) {
        ctx.request_quit();
        return true;
    }
    if (sid.empty() ? ctx.app.ClearAppNotice() : ctx.app.ClearTabNotice(sid)) return true;
    return false;
}

// The app's own keys, which work wherever the keyboard is -- a focused panel
// may not take them: ctrl+c's quit (and busy cancel, see DispatchBindings),
// app.quit, and the panel focus cycle that is the way back to the prompt.
bool DispatchAppKeys(KeyContext& ctx, const ftxui::Event& event) {
    // ctrl+c first: reserved (keybindings.cpp's ReservedKeys), so no binding
    // on it may run instead of the cancel / quit.
    if (event == ftxui::Event::CtrlC) return Interrupt(ctx, event);
    if (ctx.keymap.Matches("app.quit", event)) {
        ctx.request_quit();
        return true;
    }

    // Panel focus cycling through the VISIBLE plugin panels, the side view
    // and the prompt (see CyclePanelFocus and the header's focus-rule
    // contract). With none visible the key falls through: the action has nothing to act
    // on, and a user who bound it to an editing key (the old ctrl+e
    // default) keeps that key working in the prompt whenever no panel is
    // up.
    if (ctx.keymap.Matches("panel.focus.next", event) ||
        ctx.keymap.Matches("panel.focus.prev", event)) {
        const bool any_panel_visible = std::any_of(
            ctx.plugin_views.begin(), ctx.plugin_views.end(), [](const auto& entry) {
                return entry.visible && plugins::IsDocked(entry.view->spec().placement);
            });
        if (any_panel_visible) {
            CyclePanelFocus(ctx.plugin_views, ctx.keymap.Matches("panel.focus.next", event));
            return true;
        }
    }

    return false;
}

// Core's bindings, then the view toggles -- everything HandleGlobalKey
// dispatches after a focused panel's turn (see its order comment there).
// `chat_has_keys`: false while a plugin panel holds the keyboard -- the
// chat surface's own actions (scroll, copy, ...) are then not the key's: the
// chat is behind the panel, not the thing the user is driving.
bool DispatchBindings(KeyContext& ctx, const ftxui::Event& event, bool chat_has_keys = true) {
    using ftxui::Event;
    using ftxui::Mouse;

    const std::string& sid = ctx.focused;

    if (ctx.keymap.Matches("turn.cancel", event) && Interrupt(ctx, event)) return true;

    // The ACTIVE tab filter (TabFilter): every tab-keyed navigation below
    // acts on the VISIBLE set. A filter that hid tabs from the bar but not
    // from alt+down/up would cycle focus through tabs the user cannot see;
    // tab.goto.N's index contract is "the number the bar prints", which is
    // the filtered list's numbering. jump.attention is the one exception
    // (its own branch, below): it scans everything, deliberately.
    const TabFilter filter = ctx.app.ActiveTabFilter();

    if (ctx.keymap.Matches("tab.next", event)) {
        const auto target = NextVisibleTab(ctx.app.GetAllTabs(), filter, sid, /*forward=*/true);
        if (!target.empty()) ctx.app.SetFocusedTab(target);
        return true;
    }
    if (ctx.keymap.Matches("tab.previous", event)) {
        const auto target = NextVisibleTab(ctx.app.GetAllTabs(), filter, sid, /*forward=*/false);
        if (!target.empty()) ctx.app.SetFocusedTab(target);
        return true;
    }
    // tab.filter_group / tab.filter_agents: two toggles over the ONE shared
    // filter state (TabFilter). The active filter pressed again returns to
    // All; the other replaces it. When the new filter would hide the focused
    // tab (Agents over a subagent), ApplyTabFilterDecision moves focus to
    // the group's root in the same press, so focus never sits on a tab the
    // bar does not show. Unfiltering (back to All) touches no focus.
    if (ctx.keymap.Matches("tab.filter_group", event) ||
        ctx.keymap.Matches("tab.filter_agents", event)) {
        const auto tabs = ctx.app.GetAllTabs();
        const auto decision = ApplyTabFilterToggle(
            ctx.app.ActiveTabFilter(),
            ctx.keymap.Matches("tab.filter_group", event) ? TabFilter::Group : TabFilter::Agents,
            tabs, sid);
        if (!decision.focus_tab_id.empty()) ctx.app.SetFocusedTab(decision.focus_tab_id);
        ctx.app.SetTabFilter(decision.filter);
        return true;
    }
    // tab.goto.1..9: straight to the Nth tab, in tab-bar order (the number the
    // bar prints before each name) -- the FILTERED list when a tab filter is
    // active, per the ActiveTabFilter note above. A number past the last tab
    // is consumed and ignored, like tab.next at an edge. The names are built
    // once, not per event.
    static const std::array<std::string, 9> kGotoActions = [] {
        std::array<std::string, 9> names;
        for (std::size_t i = 0; i < names.size(); ++i) {
            names[i] = "tab.goto." + std::to_string(i + 1);
        }
        return names;
    }();
    for (std::size_t i = 0; i < kGotoActions.size(); ++i) {
        if (!ctx.keymap.Matches(kGotoActions[i], event)) continue;
        const auto visible = FilterTabs(ctx.app.GetAllTabs(), filter, sid);
        if (i < visible.size()) ctx.app.SetFocusedTab(visible[i].tab_id);
        return true;
    }
    const bool group_next = ctx.keymap.Matches("group.next", event);
    const bool group_prev = ctx.keymap.Matches("group.previous", event);
    if (group_next || group_prev) {
        // Between root groups: focus the next (or previous) ROOT tab. The
        // index math is NextRootGroup, above -- this is the same shape of
        // "find my index among a filtered subset" bug that jump.attention
        // had (below). Runs over the VISIBLE set: under the Agents filter
        // that is the roots themselves; under Group the cycle stays inside
        // the visible group.
        const auto visible = FilterTabs(ctx.app.GetAllTabs(), filter, sid);
        const auto target = NextRootGroup(visible, sid, group_next);
        if (!target.empty()) ctx.app.SetFocusedTab(target);
        return true;
    }
    if (ctx.keymap.Matches("notice.dismiss", event)) {
        // Consumed only when there was a notice to close: the key otherwise
        // reaches the editor unchanged. With no tab open, the welcome
        // screen's own notice line is the one on screen.
        return sid.empty() ? ctx.app.ClearAppNotice() : ctx.app.DismissTabPersistentNotice(sid);
    }
    if (ctx.keymap.Matches("jump.attention", event)) {
        // Crosses groups; wraps. Only tabs carrying the ! glyph qualify.
        // Scans starting just AFTER the focused tab -- not a fixed index,
        // which ignored which tab was actually focused and could "jump" to
        // the focused tab itself, a visible no-op exactly when Waiting is
        // the reason someone pressed the key. See NextAttentionTab, which
        // this bug is now a unit test of.
        //
        // Scans ALL tabs, filtered or not: this is the cross-group RESCUE
        // verb, and a '!' hidden by the tab filter is exactly when it is
        // needed most (the tab bar's filter badge shows the hidden count).
        // When the target IS filtered out, the filter clears first so the
        // jump is actually visible -- one keypress always lands on the
        // prompt, never on nothing.
        const auto tabs = ctx.app.GetAllTabs();
        const auto target = NextAttentionTab(tabs, sid);
        if (!target.empty()) {
            const auto visible = FilterTabs(tabs, filter, sid);
            const bool target_visible = std::any_of(visible.begin(), visible.end(),
                                                    [&](const auto& tab) {
                                                        return tab.tab_id == target;
                                                    });
            if (!target_visible) ctx.app.SetTabFilter(TabFilter::All);
            ctx.app.SetFocusedTab(target);
        }
        return true;
    }
    if (ctx.keymap.Matches("session.picker", event)) {
        // Always OPENS, never toggles closed -- see the KeyContext field
        // comment: the modal has exclusive input while shown, so this key
        // is unreachable again until it closes some other way, and the old
        // `show_picker = !show_picker` toggle's close half was dead code.
        ctx.open_picker();
        return true;
    }
    if (ctx.keymap.Matches("agent.picker", event)) {
        ctx.open_agent_picker();
        return true;
    }
    if (ctx.keymap.Matches("model.picker", event)) {
        ctx.open_model_picker();
        return true;
    }
    if (ctx.keymap.Matches("permission.cycle", event)) {
        // shift+tab cycles normal -> bypass -> allow-only -> normal as a
        // DIRECT wire event (SendSetRunMode) -- no command, no confirmation
        // modal: the keybinding IS the confirmation. The server applies the
        // change immediately (an atomic flip, like SetPaused), so a mid-turn
        // press gates the running turn's very next tool call; the metadata
        // event it publishes is what the status bar's {permission_mode}
        // segment refreshes from. An unknown/absent mode string counts as
        // normal (the server default a fresh session starts on).
        if (!sid.empty()) {
            // GetDetails is TAB-keyed (the focused handle may be a
            // sessionless tab); the mode switch itself is a session-keyed
            // wire event, so a sessionless tab simply has nothing to cycle.
            const auto details = ctx.app.GetDetails(sid);
            // The cycle advances from the QUEUED mode when one is pending:
            // the event is now applied server-side within microseconds, but
            // the round-trip metadata event still lands on a later read, and
            // cycling from the not-yet-refreshed applied value would make two
            // rapid presses repeat the first transition instead of walking
            // normal -> bypass -> allow-only.
            const std::string& current = details.desired_permission_mode.empty()
                                             ? details.permission_mode
                                             : details.desired_permission_mode;
            const std::string session = ctx.app.FocusedSessionId();
            if (session.empty()) {
                // Said, not swallowed: a dead key reads as a broken one.
                ctx.app.TabNotice(sid, "no permission mode to cycle yet: the session starts "
                                       "with this tab's first message");
                return true;
            }
            ctx.app.SendSetRunMode(session, NextPermissionRunMode(current));
        }
        return true;
    }
    if (ctx.keymap.Matches("turn.background", event)) {
        // turn.background: stop WAITING on the running tool calls without stopping
        // them -- each backgroundable one acks to the model at once and
        // reports its result later, the turn carries on. A direct wire event
        // like pause (no confirmation: nothing is lost). Answered on the
        // notice line either way: a press that silently did nothing (no
        // running call can move) reads as a broken key.
        if (!sid.empty()) {
            const std::string session = ctx.app.FocusedSessionId();
            const std::size_t moved = session.empty() ? 0 : ctx.app.SendBackgroundTools(session);
            ctx.app.TabNotice(sid, moved == 0
                                       ? "no running tool call can move to the background"
                                       : "moving " + std::to_string(moved) +
                                             (moved == 1 ? " tool call" : " tool calls") +
                                             " to the background");
        }
        return true;
    }
    if (ctx.keymap.Matches("session.pause", event)) {
        // alt+p toggles the session's pause state as a DIRECT wire event
        // (SendSetPaused) -- no command, no confirmation modal: the
        // keybinding IS the confirmation, the same contract shift+tab's
        // run-mode cycle has. The server applies this on its reader thread
        // (an atomic flip), so a mid-turn press takes effect at the next
        // tool-call return of the running turn rather than at a turn
        // boundary -- exactly the contract the run-mode switch now shares.
        // A sessionless tab has nothing to pause.
        if (!sid.empty()) {
            const std::string session = ctx.app.FocusedSessionId();
            if (session.empty()) {
                ctx.app.TabNotice(sid, "nothing to pause yet: the session starts with this "
                                       "tab's first message");
                return true;
            }
            const bool current = ctx.app.GetDetails(sid).paused;
            ctx.app.SendSetPaused(session, !current);
        }
        return true;
    }
    if (ctx.keymap.Matches("chat.load_older", event)) {
        // Session-keyed fetch: a sessionless tab has no scrollback to page.
        if (const std::string session = ctx.app.FocusedSessionId(); !session.empty()) {
            ctx.app.RequestScrollback(session, /*newest=*/false);
        }
        return true;
    }
    if (event.is_mouse()) {
        // Event::mouse() isn't const-qualified upstream, unlike is_mouse();
        // a local mutable copy is cheap and this handler never mutates it.
        Event mouse_event = event;
        const auto& mouse = mouse_event.mouse();
        // Left-press on a tab-bar cell focuses that tab.
        if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed && ctx.tab_at) {
            if (const std::string tab = ctx.tab_at(mouse.x, mouse.y); !tab.empty()) {
                ctx.app.SetFocusedTab(tab);
                return true;
            }
        }
        // Left-press on the persistent notice's [x] closes it.
        if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed &&
            ctx.notice_close_at && !sid.empty() && ctx.notice_close_at(mouse.x, mouse.y)) {
            ctx.app.DismissTabPersistentNotice(sid);
            return true;
        }
        // Plugin panels and the side view are drawn by the frame, not
        // attached to FTXUI's tree, so their mouse events come from here. One
        // the last frame did not draw gets none: its box is stale.
        //
        // The side view first, for a pointer over it: on a narrow terminal
        // it is drawn over the chat, which must not take the wheel or a
        // click meant for it.
        for (auto& entry : ctx.plugin_views) {
            if (entry.view->spec().placement == plugins::ViewPlacement::Side && entry.visible &&
                entry.drawn && entry.box.Contain(mouse.x, mouse.y) && OfferToView(entry, event)) {
                return true;
            }
        }
        // The chat's own: the wheel over it, a click on a collapsible or a
        // queued row. Anything else falls through.
        if (!sid.empty() && ctx.chat_mouse && ctx.chat_mouse(sid, event)) return true;
        // Then the panels: the focused one's, or with no PANEL focused (the
        // side view may hold the keyboard) every drawn one's in order (each
        // checks whether the pointer is over it).
        plugins::PluginViewEntry* focused_panel = FocusedPanel(ctx.plugin_views);
        if (focused_panel != nullptr &&
            focused_panel->view->spec().placement != plugins::ViewPlacement::Panel) {
            focused_panel = nullptr;
        }
        for (auto& entry : ctx.plugin_views) {
            if (entry.view->spec().placement != plugins::ViewPlacement::Panel || !entry.visible ||
                !entry.drawn) {
                continue;
            }
            if (focused_panel != nullptr && &entry != focused_panel) continue;
            if (OfferToView(entry, event)) return true;
        }
    }
    for (const auto& action : ctx.chat_actions) {
        if (!chat_has_keys) break;
        if (!ctx.keymap.Matches(action, event)) continue;
        if (!sid.empty() && ctx.chat_action) ctx.chat_action(sid, action);
        return true;
    }
    if (ctx.keymap.Matches("tab.close", event)) {
        if (!sid.empty()) {
            // Closing a ROOT tab takes its whole group: TabsToClose stages
            // the group in render order -- root FIRST, children after (the
            // old "children first" claim inverted the actual order). ONE
            // confirmation if any of it is in flight; app.cpp's confirm modal
            // owns staging that (PendingClose, show_quit_confirm) and now
            // asks close-vs-detach -- "detach" ends the streams with an
            // explicit EndSession{DETACH} so the sessions keep running
            // (/sessions reattaches), "close anyway" TERMINATEs. Idle groups
            // close straight through: the bare stream drop reads as a DETACH
            // server-side either way. This function stays ignorant of both
            // types.
            const auto tabs = ctx.app.GetAllTabs();
            auto ids = TabsToClose(tabs, sid);
            if (AnyWorkInFlight(tabs, ids)) {
                ctx.confirm_close(std::move(ids));
            } else {
                for (const auto& id : ids) ctx.close_tab(id);
            }
        }
        return true;
    }
    // Plugin views, after every core action: any view id bound in
    // keybindings.json toggles its visibility. The ids were registered as
    // runtime defaults (EnsureDefault) BEFORE the keymap was built, so the
    // keymap already knows them -- a user's file that already names them
    // still wins (EnsureDefault only fills what's unbound). The first view
    // bound to a key takes it (tui_bootstrap warns about a second).
    for (auto& entry : ctx.plugin_views) {
        if (ctx.keymap.Matches(entry.surface_id, event)) {
            // A side view that is open but off the screen -- the narrow
            // terminal's overlay, put away when the keyboard left it -- is
            // brought back by its key, not closed unseen.
            const bool off_screen =
                entry.view->spec().placement == plugins::ViewPlacement::Side && !entry.drawn;
            if (!entry.visible || off_screen) {
                ShowPluginView(ctx.plugin_views, entry, *ctx.plugin_modal_child_slot,
                               ctx.show_plugin_modal);
                return true;
            }
            // Toggle off. Focus follows -- see the header's focus-rule
            // contract.
            entry.visible = false;
            if (plugins::IsDocked(entry.view->spec().placement)) {
                FocusPanelOnClose(entry);
            } else {
                ctx.show_plugin_modal = false;
            }
            return true;
        }
    }
    return false;
}

}  // namespace

bool HandleGlobalKey(KeyContext& ctx, const ftxui::Event& event) {
    // The order, top to bottom:
    //   1. the app's own keys (DispatchAppKeys) -- ctrl+c, app.quit and the
    //      panel focus cycle work everywhere;
    //   2. a FOCUSED panel holds the keyboard: it is offered the key first.
    //      Escape it declines gives the keyboard back to the prompt; so does
    //      a printable key it declines, and that key goes on to the prompt --
    //      the prompt is the one text input, and a key typed at a panel that
    //      takes no text is never lost. Then the global bindings run (they
    //      yield to the panel, they do not stop working -- tab keys,
    //      pickers, the view toggles, so a panel's own toggle closes it)
    //      except the chat surface's actions, whose chat is behind the
    //      panel; whatever is left is swallowed. Mouse events are not the
    //      keyboard's: they take the ordinary path;
    //   3. otherwise the prompt editor's claims (an open suggestion list),
    //      keys only;
    //   4. core's bindings, turn.cancel's interrupt first, then tab
    //      navigation, pickers, turn and session keys, the mouse (tab bar,
    //      notice, chat, panels), the chat's actions, tab.close, and last
    //      the view toggles (DispatchBindings);
    //   5. what nothing took falls through to the prompt editor.
    if (event == ftxui::Event::Custom) return false;   // the redraw pump's, not a key
    if (DispatchAppKeys(ctx, event)) return true;
    if (!event.is_mouse()) {
        if (auto* panel = FocusedPanel(ctx.plugin_views)) {
            if (OfferToView(*panel, event)) return true;
            if (event == ftxui::Event::Escape) {
                FocusPanelOnClose(*panel);
                return true;
            }
            if (IsTypedText(event)) {
                // On to the prompt (below), the keyboard with it.
                FocusPanelOnClose(*panel);
            } else {
                DispatchBindings(ctx, event, /*chat_has_keys=*/false);
                return true;
            }
        }
    }
    // The focused prompt editor's own keys (PromptEditor::Claims): an open
    // @/-suggestion list's navigation, accept and dismiss keys, ahead of the
    // busy-turn Escape that would otherwise eat them.
    // Keys only: a mouse event is the tab bar's, the notice's or the chat's,
    // whatever an editor claims.
    if (!event.is_mouse() && ctx.editor_claims && ctx.editor_claims(event)) return false;
    return DispatchBindings(ctx, event);
}

bool TakesKeyOnlyWhenActing(std::string_view action) {
    // Each one's dispatch returns false, leaving the key to the editor, when
    // its condition is absent (DispatchBindings, HandleGlobalKey).
    return action == "turn.cancel" || action == "notice.dismiss" ||
           action == "panel.focus.next" || action == "panel.focus.prev";
}

std::vector<std::string> FixedKeyShadowWarnings(
    const Keybindings& keys, std::string_view slot,
    const std::vector<plugins::DeclaredAction>& actions,
    const std::function<bool(const std::string&)>& dispatches) {
    std::set<std::pair<std::string, std::string>> said;  // (binding, slot action)
    std::vector<std::string> out;
    // Sorted by action: keys.all() is a hash map, and the lines are read.
    std::vector<std::pair<std::string, std::string>> bindings(keys.all().begin(),
                                                              keys.all().end());
    std::sort(bindings.begin(), bindings.end());
    for (const auto& action : actions) {
        for (const auto& fixed : action.fixed_keys) {
            for (const auto& [bound_action, key] : bindings) {
                // The slot's own actions are its own business (a declared
                // action outranks the slot's fixed keys).
                const bool own = std::any_of(actions.begin(), actions.end(),
                                             [&](const auto& a) { return a.id == bound_action; });
                if (key.empty() || own || !dispatches(bound_action)) continue;
                if (!KeysCollide(key, fixed)) continue;
                if (!said.emplace(bound_action, action.id).second) continue;
                const std::string when = TakesKeyOnlyWhenActing(bound_action)
                                             ? " whenever it has something to act on"
                                             : "";
                out.push_back("'" + key + "' bound to '" + bound_action + "' takes " + fixed +
                              " before the " + std::string(slot) + "'s '" + action.id +
                              "' sees it" + when + " -- rebind '" + bound_action +
                              "' in keybindings.json to get it back");
            }
        }
    }
    return out;
}

}  // namespace minimal::client
