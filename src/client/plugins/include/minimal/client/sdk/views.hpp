#pragma once

// What a plugin adds to the TUI's surface: views (panels and modals), start
// views, prompt renderers (the modal for a prompt kind) and client-side
// /-commands.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/declared_action.hpp"
#include "minimal/client/sdk/member_path.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/v1/fwd.hpp"

namespace minimal::client::plugins {

// --- Prompt renderers (keyed by plugin prompt kind) -------------------------

// What a prompt renderer answers with -- the PluginPromptResponse minus the
// request id, which the host fills in. `answer` is sent only with ANSWERED.
struct PromptReply {
    v1::PromptOutcome outcome = v1::kPromptOutcomeDismissed;
    nlohmann::json answer = nullptr;
    // With DISMISSED: the user closed the prompt to stop -- the host cancels
    // the turn right after relaying the dismissal (an Escape that closes a
    // prompt means what Escape means everywhere else). Ignored with ANSWERED.
    bool stop_turn = false;
};

// Which session of the tab's unit asks. A tab answers the questions of
// every member of its unit, so a question from a member the chat is not
// showing must be MARKED as that member's -- a distinct line and style
// (`⤷ from research › "find callers"`), never mistakable for the shown
// session's own -- the renderer's obligation (docs/EXTENSIBILITY.md §4.2).
struct PromptOrigin {
    std::string session_id;   // "" for the TUI's own questions (quit)
    // Where the asker sits: the unit's root first, the asker last (one entry
    // when the root asks). Empty for the TUI's own.
    MemberPath path;
    // The asker is not the member the chat shows.
    bool elsewhere = false;
};

// Everything a prompt renderer builds its modal FROM. Valid only for the
// Make() call: a component copies whatever it keeps.
struct PromptView {
    std::string_view kind{};
    // The server plugin's request, parsed from PluginPromptRequest.payload_json.
    const nlohmann::json& payload;
    // Who is asking, for the modal's wording: the asking session's agent
    // label ("" for the main agent, e.g. "review" for a subagent).
    std::string_view asker{};
    PromptOrigin origin = {};
};

// Draws one KIND of prompt as a modal: a plugin kind (docs/EXTENSIBILITY.md,
// "Plugin prompts" -- the client half of a server plugin that calls
// ToolContext::prompt_user), or one of core's own three, "permission",
// "permission_batch" (several permissions waiting in a unit at once) and
// "confirmation" (§4.2: their payloads and answers; all three required at
// startup). The host shows it in its modal layer, rebuilds it per request id,
// and sends whatever `on_reply` receives. A kind with no renderer, or a Make()
// that throws, is answered at once -- UNAVAILABLE for a plugin kind, deny /
// "do not proceed" for core's -- never left hanging.
class PromptRenderer {
public:
    virtual ~PromptRenderer() = default;
    virtual std::string_view kind() const = 0;
    // `theme` outlives the component. Call `on_reply` once per answer. The
    // first answer that goes out is the only one: the host drops any later
    // call, though the component may still see keys until the host closes
    // the prompt (at its next pass, not at once). One the host refuses (a
    // stalled stream) keeps the prompt and this component up, so a later
    // key's answer is the retry -- never latch for good after the first call.
    // A refused dismissal with `stop_turn` does not cancel the turn either.
    virtual ftxui::Component Make(const PromptView& prompt, const Theme& theme,
                                  std::function<void(PromptReply)> on_reply) const = 0;
    // The prompt's own keys, rebindable in keybindings.json like a view's
    // (ViewSpec::actions): each id's `default_key` is registered at startup
    // where nothing binds it, the keymap help lists it, and the prompt
    // matches its events against it (ActionKeys) -- only while it is up, so
    // one may sit on a plain key. Ids: the kind's word plus a name
    // ("approvals.allow").
    virtual std::vector<DeclaredAction> Actions() const { return {}; }
};

// --- Views (additive: panel, side view or modal) ----------------------------

// Where the frame puts a view. A Panel sits under the tab body, above the
// prompt editor, beside the other open panels. A Side view takes the column
// at the frame's left, from under the tab bar down to the status bar, with
// the tab body, the panels and the editor to its right -- one side view at a
// time: showing one hides the other. The column's width is ui.json's
// side_panel.width; on a terminal too narrow to keep it beside the chat the
// side view is drawn over the chat instead, and only while it has the
// keyboard. Panels and side views share the focus rules (a focused one holds
// the keyboard, a printable key it declines goes back to the prompt) and
// read their rows from HostUi::PanelRows. A Modal renders in the modal layer.
enum class ViewPlacement { Panel, Modal, Side };

struct ViewSpec {
    // The canonical id: what the plugin's own code addresses (HostUi view
    // requests). Users address the SURFACE name -- this id, or the
    // client-plugins.json alias that renamed it (keybindings.json, view hints).
    std::string id;
    std::string title;
    ViewPlacement placement = ViewPlacement::Panel;
    // Registered as the DEFAULT binding only if the user's keybindings.json
    // does not already name this id (Keybindings::EnsureDefault).
    std::string default_keybinding = {};
    // The job core opens this view for, when it has one: "sessions",
    // "subagents", "agents", "models", "subagent-models" (ctrl+o, /agent,
    // /model, a first message waiting on a choice, the server's view hints).
    // A role is not a name -- an alias renaming the view leaves it intact.
    // "" = no role; core never opens the view on its own.
    std::string role = {};
    // The view's own keys, rebindable in keybindings.json like core's: each
    // id's `default_key` is registered where nothing binds it yet, and the
    // keymap help lists it. They work only while the view has the keyboard
    // (a focused panel, the open modal) -- the view matches them itself on
    // the events it gets (ActionKeys::Matches) -- so one may sit on a key a
    // global action also uses: the view sees the key first. Ids: the view's
    // id plus a name ("tasks.panel.scope"), or the list widget's shared
    // `list.*` ids (ListActions(), list_model.hpp), which every list view
    // declares the same way, so one rebinding moves them in every list. An
    // id is one binding: a plugin's views may share their own ids (a panel
    // and its finder) with the same default; another plugin's id is refused.
    std::vector<DeclaredAction> actions = {};
};

// The keys bound to declared actions (ViewSpec::actions), as keybindings.json
// resolved them: what a view, or a widget it builds, matches its events
// against. Read from the UI thread only (render, an event); usable once the
// plugins are registered -- before that nothing matches.
class ActionKeys {
public:
    virtual ~ActionKeys() = default;
    // Whether `event` is the key bound to `action` in keybindings.json (or
    // its declared default); never for one unbound with "", or an id bound
    // nowhere.
    virtual bool Matches(std::string_view action, const ftxui::Event& event) const = 0;
    // The key bound to `action`, for hints ("" when none).
    virtual std::string KeyFor(std::string_view action) const = 0;
};

// A self-contained view. Panels render in the panel region, side views in
// the side column; modals render in the modal layer -- BELOW the quit confirmation and the permission modal,
// always: a plugin modal cannot preempt or mask the security UI (the invariant
// is structural in the host's modal nesting, and tested).
class View {
public:
    virtual ~View() = default;
    virtual const ViewSpec& spec() const = 0;
    virtual ftxui::Component component() = 0;

    // Called after the theme is loaded (views register before it), and again
    // on every /theme switch. Without it the interface's own "colors come
    // from theme roles" contract (see plugin_abi.h's View docs) is
    // unimplementable: a view has no other route to the resolved theme.
    // Default no-op so views that hardcode styles keep compiling. A throw
    // here disables nothing yet (the host catches); render-time calls are
    // contained separately.
    virtual void OnTheme(const Theme& theme) { (void)theme; }

    // Called on the UI thread each time the host makes the view visible (a
    // command's view_hint, or its keybinding toggling it on) -- the moment a
    // view over live server state (the mcp picker) starts a fresh fetch. Must
    // not block: kick background work and return. Default no-op. A throw is
    // contained by the host (logged; the view still opens). Const, like the
    // rest of the dispatch surface (PluginViewEntry holds a const View*): a
    // view keeps whatever it kicks behind its own pointer members.
    virtual void OnShow() const {}
};

// --- Start views (additive: the initial view on start) ----------------------

// The initial view rendered while there is no conversation content yet: the
// app-level empty state (no tab open) and a freshly opened session before its
// first message arrives. Additive -- every registered start view renders,
// stacked in registration order; a duplicate id is fatal through the shared
// name resolution like every other view id.
//
// Element, not Component: a start view is non-interactive decoration, which
// keeps the 20 Hz render contract trivially cheap. The per-render session id
// is what lets a plugin vary its art per session (a generator keyed by
// session_id -- regenerating inside Render() with no key would re-randomize
// every frame at 20 Hz).
class StartView {
public:
    virtual ~StartView() = default;
    virtual const ViewSpec& spec() const = 0;
    // `session_id` empty = the app-level empty state (no tab open). Colors
    // come from theme roles, never hardcoded (the same contract as every
    // other render seam); missing roles fall back to Color::Default.
    virtual ftxui::Element Render(const std::string& session_id, const Theme& theme) const = 0;
};

// A client-side /-command a plugin contributes: it runs in the TUI and never
// reaches the server (compare a server plugin's command, which runs on the
// session worker). Listed in /-autocomplete and the /help overlay beside the
// server's commands; a name the client's own commands already use is ignored
// with a startup warning. Run() executes on the UI thread: cheap, never
// blocking -- hand slow work to the plugin's own thread, then RequestRedraw or
// ShowView through the context's HostUi.
class ClientCommand {
public:
    virtual ~ClientCommand() = default;
    virtual std::string_view name() const = 0;      // without the leading '/'
    // The autocomplete and /help line. A listed command with an empty one
    // is left out of the catalog (it still dispatches).
    virtual std::string_view summary() const = 0;
    virtual bool requires_session() const { return false; }
    // Answers at once even while a turn is in flight (it opens a view,
    // switches the theme): the catalog marks it "(runs during a turn)".
    virtual bool runs_beside_turn() const { return false; }
    // False: the command only intercepts some forms of a SERVER command of
    // the same name (the bare `/model` that opens a picker, while
    // `/model <ref>` stays the server's) -- not listed on its own; the
    // catalog lists the server's entry.
    virtual bool listed() const { return true; }
    // `positional`: whitespace-split arguments; `raw`: everything after the
    // name, untouched. Returns whether it handled the line; false passes it
    // on to the server's command of that name (an intercept declining a
    // form it does not own).
    virtual bool Run(const std::vector<std::string>& positional, const std::string& raw) = 0;
};

}  // namespace minimal::client::plugins
