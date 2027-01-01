#pragma once

// Pure tab-set computations backing the TUI's global keybindings
// (app.cpp "global keybindings"). Extracted specifically because this is
// where TWO real bugs lived, both in exactly this kind of index/scan math:
// the attention-jump scan starting from a fixed index instead of the focused
// tab (so it could jump backwards, or land back on the very tab that was
// Waiting), and the group-navigation cycle needing the same "find my own
// index among a subset" shape -- now the member moves and jumps. `RunTui` (tui_app.cpp) is one long
// function with no test surface reachable through it (three of the TUI's
// worst bugs shipped and went unnoticed for a full milestone specifically
// because nothing there is unit-testable); pulling the PURE parts out into
// functions over `AppState::TabSnapshot` -- a value type, no FTXUI, no
// AppState instance required -- means this class of bug is now a directly
// testable one instead of something only a person at a keyboard finds.
//
// The PURE functions below touch neither AppState nor FTXUI: (tabs, ...) ->
// result, over the value snapshot the frame already takes. The KeyContext /
// HandleGlobalKey half further down is the dispatch those feed, and does.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>

#include "minimal/client/keybindings.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/sdk/prompt_editor.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/unit_index.hpp"

namespace minimal::client {

// tab.next / tab.previous: the next (or previous) tab after `focused`,
// wrapping. A `focused` matching no tab (including "") starts the cycle: forward
// lands on the first tab, backward on the last. "" when there are no tabs.
std::string NextTab(const std::vector<AppState::TabSnapshot>& tabs, const std::string& focused,
                    bool forward);

// A member to jump to: its tab and its session.
struct MemberJump {
    std::string tab_id;
    std::string session_id;
};

// jump.attention / jump.failed: the next member `pick` accepts, scanning every
// tab's members (tab order, then each unit's tree order) from JUST AFTER the
// focused tab's shown member and wrapping across every tab. Nullopt if none
// qualify, including when the only qualifying member is the one shown -- in
// any tab listing it (a popped-out member is in two).
std::optional<MemberJump> NextMemberWhere(const std::vector<AppState::TabSnapshot>& tabs,
                                          const std::string& focused,
                                          const std::function<bool(const MemberRow&)>& pick);

// True if any of `ids` is Thinking, Working, or Waiting, or has anything in
// its unit doing so or still to send (TabSnapshot::unit_busy: a backlog
// queued on one of its slots) -- the busy states that make closing/quitting
// destructive enough to confirm.
bool AnyWorkInFlight(const std::vector<AppState::TabSnapshot>& tabs,
                    const std::vector<std::string>& ids);

// tab.close: what closing `tab` asks first. Nothing busy in its unit
// (TabSnapshot::unit_busy, unsent queued work included), or a
// popped-out member (its unit's own tab, open or not, is where its work is
// decided): nothing, it closes. A session unit with work in flight: detach
// (it keeps running) / stop all (the root ends, and the runs it owns with
// it) / cancel. A run group: detach / cancel -- its members are other
// processes' runs, not this tab's to stop -- and so is a unit the tab only
// watches (TabSnapshot::watching): another client drives it.
enum class CloseAsk {
    kNone,
    kStopOrDetach,
    kDetachOnly,
};
CloseAsk CloseAskFor(const AppState::TabSnapshot& tab);

// ctrl+c in any encoding a terminal sends it in (the legacy byte, kitty's,
// modifyOtherKeys'): the reserved cancel / quit key (keybindings.cpp
// ReservedKeys), which no binding may take.
bool IsCtrlC(const ftxui::Event& event);

// The parsed form of a Keybindings document, built ONCE after keybindings.json
// (plus every plugin view's EnsureDefault) has settled, rather than re-parsed
// per event. `with_keys` (app.cpp's global-keybinding CatchEvent) used to do
// `MatchesAny(event, KeyToEvents(keys.KeyFor(action)))` per action per EVENT
// -- ~13 core actions plus one per plugin view, evaluated on every keystroke
// AND every 20 Hz pump tick -- and each KeyFor allocates a std::string,
// each ParseKeySpec lowercases into a new string, splits it into a
// vector<string>, and builds Event objects with their own string payloads.
// A table never changes after startup; re-deriving it per event was pure
// waste for a lookup that reduces to a hash probe plus a linear compare
// against (almost always) one or two candidate Events.
class ResolvedKeymap {
public:
    // Parses every action `keys` binds (core defaults, the user's file, and
    // any plugin-view EnsureDefault entries already folded in by the time
    // this runs -- see app.cpp's load ordering comment). An action whose key
    // spec parses to no known Event is recorded in Unmapped() rather than
    // silently matching nothing forever with no diagnostic; one bound to ""
    // is unbound on purpose and is not.
    static ResolvedKeymap Build(const Keybindings& keys);

    // Whether `event` matches ANY of `action`'s parsed candidate Events. An
    // action Build() never saw (never bound, or bound to an unparseable key)
    // matches nothing -- the same "no mapping" outcome KeyFor's empty
    // fallback produced before.
    bool Matches(std::string_view action, const ftxui::Event& event) const;

    // (action, key) pairs whose key spec parsed to zero candidate Events --
    // the startup-warning condition ParseKeySpec's own header documents
    // ("a name the terminal cannot encode matches nothing"). Named PAIRS,
    // not just actions, so a caller's warning can name the offending key
    // spec too, same as the loop this replaces.
    const std::vector<std::pair<std::string, std::string>>& Unmapped() const {
        return unmapped_;
    }

private:
    // Transparent lookup: Matches takes a string_view and runs ~20 times per
    // key event -- the materialized std::string per probe was allocation
    // churn on the hot input path for zero benefit.
    struct StringViewHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };
    struct StringViewEqual {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept {
            return a == b;
        }
    };
    std::unordered_map<std::string, std::vector<ftxui::Event>, StringViewHash, StringViewEqual>
        table_;
    std::vector<std::pair<std::string, std::string>> unmapped_;
};

// Everything app.cpp's with_keys handler used to close over by `[&]`,
// bundled so the dispatch body itself can live here. Every reference/pointer
// field aliases an object TuiApp owns for the whole frame loop's lifetime,
// and TuiApp builds ONE KeyContext and keeps it for that whole loop -- so
// every aliased object must stay at its address until the loop ends (the
// same address-stability rule TuiEnvironment's fields follow). The few actions that need app.cpp-only state (TabUi's per-tab chat
// scroll, PendingClose's confirmation staging) go through callbacks instead
// of exposing those types here -- keybinding_dispatch stays ignorant of
// both, the same way it already was of AppState's internals.
struct KeyContext {
    AppState& app;
    const ResolvedKeymap& keymap;
    const std::string& focused;   // the focused TAB id (TabMaintenance::Focused), this frame
    // Its shown member's VIEW id (TabMaintenance::FocusedView): what the chat
    // pane is keyed by.
    const std::string& focused_view;

    bool& show_plugin_modal;

    std::vector<plugins::PluginViewEntry>& plugin_views;
    // The modal layer's plugin-modal slot: `*plugin_modal_child_slot =
    // entry.component()` stages a modal view's component the same way
    // app.cpp's own picker/permission modals reassign their host's slot.
    std::shared_ptr<ftxui::Component>& plugin_modal_child_slot;

    // session.picker/agent.picker OPEN, never toggle-close: while the
    // picker modal is shown, ftxui::Modal() gives it exclusive input --
    // HandleGlobalKey never sees the key again until the modal closes some
    // other way (Escape, resume, delete), so a `show_x = !show_x` toggle
    // here was dead on the close half; only Escape ever actually closed it.
    // PickerController::OpenSessionPicker/OpenAgentPicker already set their
    // own show_x = true, so this needs nothing back from them.
    std::function<void()> open_picker{};
    std::function<void()> open_agent_picker{};
    // model.picker: previously reachable only via /model -- session.picker
    // and agent.picker each had a default binding, this did not.
    std::function<void()> open_model_picker{};
    std::function<void()> request_quit{};       // ctrl+q / idle ctrl+c: app.cpp owns the confirm-if-busy logic
    std::function<void(const std::string&)> close_tab{};
    // tab.close, when CloseAskFor says to ask: app.cpp stages its
    // PendingClose and opens the confirmation modal with the choices `ask`
    // names. Not called otherwise -- HandleGlobalKey closes the tab directly
    // via close_tab.
    std::function<void(const std::string& tab_id, CloseAsk ask)> confirm_close{};

    // The chat surface's declared actions (ChatSurface::Actions ids): a key
    // bound to one goes to the focused tab's pane, which does the rest.
    std::vector<std::string> chat_actions{};
    std::function<void(const std::string& view_id, std::string_view action)> chat_action{};
    // A mouse event (wheel, click) for the focused tab's pane: true when it
    // was over the chat and meant something there; a miss falls through to
    // the components below (panels, the editor, text selection).
    std::function<bool(const std::string& view_id, const ftxui::Event& event)> chat_mouse{};

    // Whether the focused tab's prompt editor claims the KEY `event` ahead of
    // core's bindings (PromptEditor::Claims: an open suggestion list's keys)
    // -- after the app's own keys (ctrl+c, app.quit, the panel focus cycle),
    // and never while a panel holds the keyboard. Never asked for a mouse
    // event. Null = it claims nothing.
    std::function<bool(const ftxui::Event&)> editor_claims{};

    // The tab whose tab-bar cell is at screen (x, y), "" for none: a left
    // press there focuses it. Null: the tab bar takes no clicks.
    std::function<std::string(int x, int y)> tab_at{};
    // Whether screen (x, y) is on the persistent notice's [x]: a left press
    // there closes it. Null: the notice takes no clicks (notice.dismiss
    // still closes it).
    std::function<bool(int x, int y)> notice_close_at{};
};

// The global-keybinding CatchEvent body (app.cpp's with_keys), as a function
// over KeyContext rather than closed-over locals: RunTui itself has no test
// surface, so this is what makes the dispatch logic reachable from a test
// (mouse wheel handling, the plugin-view panel/toggle precedence, the
// busy-vs-idle branch on ctrl+c/turn.cancel) without driving the real FTXUI
// loop. Returns whether the event was consumed, same as any CatchEvent.
bool HandleGlobalKey(KeyContext& ctx, const ftxui::Event& event);

// --- Panel focus rules (pure over the plugin view table) --------------------
//
// Side views (ViewPlacement::Side) follow every rule here as panels do.
// At most ONE visible panel is focused, and while one is it holds the
// keyboard: it is offered every key before core's bindings, and a key it
// declines never reaches the prompt (HandleGlobalKey) -- except a printable
// one, which hands the keyboard back to the prompt and is typed there: the
// prompt is the one text input. No panel focused is
// the prompt's turn. The frame draws the focused panel's chrome (border +
// title). These three are the only places the flag changes -- extracted
// from the dispatch body so the rules are testable directly (AppState's
// gRPC fixture is far too heavy for what is, in the end, a flag dance over
// a vector).
//
// OPEN: the panel the user just asked for takes focus; every other panel
// loses it. Its key on it already visible but unfocused asks for it too
// (PressViewKey).
// CLOSE: closing the focused panel gives the keyboard back to the prompt;
// closing an unfocused panel changes nothing.
// CYCLE: next/prev through the VISIBLE panels and the prompt, wrapping, in
// screen order -- the side view first, then the panels: from the prompt,
// next lands on the first and prev on the last; past either end is the
// prompt again. A side view the frame draws only while focused (the narrow
// terminal's overlay) is a stop too: landing on it shows it.

// Tells a view it was just made visible (View::OnShow), containing a throw.
void NotifyShown(const plugins::View& view);

void FocusPanelOnOpen(std::vector<plugins::PluginViewEntry>& views,
                      plugins::PluginViewEntry& entry);
void FocusPanelOnClose(plugins::PluginViewEntry& entry);
void CyclePanelFocus(std::vector<plugins::PluginViewEntry>& views, bool forward);

// Shows one plugin view, for every opener (its keybinding, a command's
// view_hint): a PANEL becomes visible; a SIDE view too, hiding any other
// side view (the column holds one) and its focus with it; a
// MODAL takes the one modal slot -- every other modal's `visible` retires
// with it (left set, that modal read as shown while it was not, and its own
// key's first press was a dead "toggle off") -- unless the entry has no
// component, when only that entry is marked hidden and the modal up stays
// up. A panel or side view -- newly shown or already showing -- takes focus
// with `take_focus` (the default; a plugin showing its own panel does not
// take the keyboard from the prompt). NotifyShown fires when it shows.
// Returns whether it showed: false only for the modal with no component.
bool ShowPluginView(std::vector<plugins::PluginViewEntry>& views,
                    plugins::PluginViewEntry& entry,
                    ftxui::Component& modal_slot, bool& show_modal, bool take_focus = true);

// A plugin view's own key (its keybinding), for a panel or a side view,
// by that view's state alone -- other views are left as they are, but for
// the keyboard moving and the side column holding one:
//   hidden                      -> shown and focused (ShowPluginView);
//   visible, keyboard elsewhere -> focused (from the prompt or another panel);
//   focused                     -> closed, the keyboard back to the prompt.
// A side view open but off the screen and not focused (the narrow
// terminal's overlay, put away when the keyboard left it) is hidden; one
// focused but not drawn yet (the frame between) is focused. A modal toggles.
void PressViewKey(std::vector<plugins::PluginViewEntry>& views, plugins::PluginViewEntry& entry,
                  ftxui::Component& modal_slot, bool& show_modal);

// Applies one queued HostUi view request (host_seams.hpp) on the UI thread,
// through the same helpers the keybinding path uses. Returns whether anything
// changed; an id no entry answers to, or an op that fits no addressed view's
// placement or state (a modal with no component cannot show), is a no-op.
bool ApplyViewRequest(std::vector<plugins::PluginViewEntry>& views,
                      const plugins::ViewRequest& request, ftxui::Component& modal_slot,
                      bool& show_modal);

// Host-level close for the ONE plugin modal slot, callable from OUTSIDE
// HandleGlobalKey's own dispatch. FTXUI's Modal() gives the shown modal
// exclusive input (see ftxui/component/modal.cpp: a Container::Tab routes
// every event to the modal alone while its show flag is true) -- so once a
// plugin modal is up, HandleGlobalKey's own toggle keybinding (which lives in
// "main", the layer Modal() stops routing to) can never fire again to close
// it. A plugin whose own component neither consumes Escape nor otherwise
// clears the flag traps every key, forever. app.cpp's plugin modal host wires
// Escape here directly, ahead of forwarding the event to the plugin, as a
// close that never depends on plugin cooperation. Finds the currently-shown
// Modal-placement entry (there is at most one, by construction) and closes
// it exactly as the toggle-off would; returns false if none was showing.
bool ClosePluginModal(std::vector<plugins::PluginViewEntry>& views,
                      std::shared_ptr<ftxui::Component>& modal_child_slot, bool& show_modal);

// permission.cycle: the next run mode in the shift+tab cycle. `current` is
// the mode string the tab is showing -- the APPLIED metadata value, or the
// QUEUED desired one when a switch is pending (the applied value only moves
// at the apply-time metadata event, so cycling from it would make two
// mid-turn presses repeat the first transition instead of walking the
// cycle). Unknown/absent strings count as "normal", the server default a
// fresh session starts on: normal -> bypass -> allow-only -> normal.
v1::PermissionRunMode NextPermissionRunMode(const std::string& current);

// The interrupt probe's per-tab busy verdict (turn.cancel / ctrl+c): the
// derived display state PLUS Snapshot::turn_in_flight, which OUTRANKS it.
// MaybeGoIdleLocked resolves the tab to Idle in the windows between message
// stops and the next provider event -- a window the local-model providers
// stretch into minutes (silent prefill, reasoning without deltas) -- while
// the turn is still alive. Trusting the display state alone made ESC dead
// and ctrl+c lethal (idle-quit) exactly there. Pure over one snapshot field
// pair so the verdict is testable without AppState's gRPC fixture.
bool TabBusyForInterrupt(bool turn_in_flight, SessionStateKind state);

// Startup's warnings for a slot's fixed keys (DeclaredAction::fixed_keys)
// that a binding dispatched before the slot takes: the slot never sees such
// a key -- typically a keybindings.json from a version whose defaults sat
// there (group.previous on alt+left). Run once every default is in `keys`
// (core's, the slots', the running views'). `dispatches` says which actions
// take a key first (core's, the chat surface's, a running view's): a name
// nothing answers to, a disabled view's or the slot's own takes nothing,
// so it is not warned about. One line per (binding, slot action) pair; a
// core action that takes its key only when it has something to act on
// (TakesKeyOnlyWhenActing) is said as taking it then, not always.
std::vector<std::string> FixedKeyShadowWarnings(
    const Keybindings& keys, std::string_view slot,
    const std::vector<plugins::DeclaredAction>& actions,
    const std::function<bool(const std::string&)>& dispatches);

// The core actions that let their key fall through to the prompt editor when
// they have nothing to act on: turn.cancel with no turn running (escape),
// notice.dismiss with no notice up, panel focus with no panel visible.
bool TakesKeyOnlyWhenActing(std::string_view action);

}  // namespace minimal::client
