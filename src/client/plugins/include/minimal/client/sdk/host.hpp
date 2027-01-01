#pragma once

// What the host gives a client plugin (docs/EXTENSIBILITY.md 4.2): the UI
// seam (frames, view control, reads), the action verbs, the attention sink,
// the sanctioned data path (ClientApi), focus and the typed host events.
// Each arrives through ClientPluginRegistrationContext; a null seam means the
// host does not offer it, which a plugin treats as degraded content, never
// an error.

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/command_catalog_entry.hpp"
#include "minimal/client/sdk/subscribe_outcome.hpp"
#include "minimal/v1/fwd.hpp"

namespace minimal::client::plugins {

// One key binding as the TUI has it: the action or view it triggers, the
// key, and -- core's vocabulary -- what it does and where it belongs.
struct KeyBindingInfo {
    std::string id{};           // "chat.scroll_up", or a plugin view's id
    std::string key{};          // "ctrl+alt+k"
    std::string description{};  // "scroll the chat up"
    std::string group{};        // "chat", ..., "plugins"
    int order = 0;              // within the group, as core lists it
};

// One tool call a tab has seen, as the tools panel shows it. Running ones
// and the recent finished ones; the persisted transcript is the record.
struct ToolActivity {
    std::string name;                     // "tool" when the server sent none
    std::string summary;                  // one line: the tool's own, or its input's
    bool running = false;
    bool failed = false;                  // finished with an error
    std::int64_t started_at_unix_ms = -1; // -1 = unknown
    std::int64_t duration_ms = -1;        // -1 while running (or unknown)
    // Its live output so far: lossy (head and tail of a capped buffer),
    // shared and immutable. Null when there is none.
    std::shared_ptr<const std::string> output;
    std::string tool_use_id;
    // The model's call arguments, shared and immutable; never null.
    std::shared_ptr<const nlohmann::json> input = std::make_shared<const nlohmann::json>();
};

// One session of a tab's unit as the TUI knows it now -- from the launches
// its streams carry, the unit's status watch and its own stream -- what a
// view listing the unit's members from the store overlays as live.
struct UnitMember {
    std::string session_id;
    std::string launched_by;   // "" for the unit's root (a group: its members)
    int level = 0;             // 0: the root / a group's member; 1: its children; ...
    std::string title;         // "" until named
    // "unknown" (announced, nothing heard since), "idle", "running",
    // "waiting" (on the user), "done" (its task over, still open) or "gone"
    // (not live: its transcript is stored).
    std::string state = "unknown";
    bool failed = false;       // its last task failed
    bool run = false;          // a run its launcher's process started, not owned
    bool attached = false;     // the TUI holds its stream
    // A plugin raised attention on it (AttentionSink).
    bool raised = false;
    bool operator==(const UnitMember&) const = default;
};

// One tab -- a unit of work: a root session and the runs under it, a run
// group's members, or one member popped out -- for views that show every tab
// (the tab bar, the tools panel).
struct TabActivity {
    std::string tab_id{};
    std::string session_id{};   // the member its chat shows; "" while the tab has no session
    std::string display_name{}; // the unit's: its root's name, or its group's ("" until named)
    // The shown member's name when it is not the unit's root ("" otherwise,
    // and until it is named).
    std::string selected_title{};
    // The shown member's: "idle", "thinking", "working", "waiting", "error"
    // or "done".
    std::string state{};
    bool attention = false;     // a member waiting on the user, or raised by a plugin
    bool focused = false;
    // The shown member is only watched here (an observer: another client
    // drives it) until the first input, which takes part.
    bool watching = false;
    std::string unit_kind = "session";   // "session" or "group"
    // The unit's root session ("" while the tab has no session), or its
    // group's id.
    std::string unit_id{};
    bool popped_out = false;    // one member, in a tab of its own
    int members = 0;            // the unit's sessions besides its root (a group: all of them)
    int members_running = 0;    // of the unit's sessions: running
    int members_waiting = 0;    // ... and waiting on the user
    // Every session of the unit the TUI knows of, in tree order (a session
    // unit's root first): the live set, bounded. History -- what ended
    // before this TUI heard of it -- is ClientApi::ListSessions' to page.
    std::vector<UnitMember> unit_members{};
    std::vector<ToolActivity> tools{}; // every member the TUI is attached to
};

// Every open tab, in tab order. `version` moves only when something here
// changed: a view keyed on it rebuilds on change, not on every frame.
struct TabActivitySnapshot {
    std::uint64_t version = 0;
    std::vector<TabActivity> tabs;
};

// One client plugin, as the TUI has it (HostUi::ClientPlugins): what
// /config lists and toggles.
struct ClientPluginInfo {
    std::string id{};              // what SetClientPluginEnabled names: its file,
                                   // "<file> (bundled|user)" when two share it
    // Its client-plugins.json entry: {"file": file, "provenance": provenance}
    // ("bundled" or "user") -- what a hand edit names.
    std::string file{};
    std::string provenance{};
    std::string name{};            // its own name; the file's stem when it never loaded
    bool enabled = false;          // on for this run
    bool enabled_in_file = false;  // client-plugins.json now: the next start's
    bool loaded = false;
    std::string error{};           // why it failed to load, when it did
    // What it registered, by registry label ("views": ["config"]).
    std::map<std::string, std::vector<std::string>> provides{};
    // Why the TUI cannot start without it ("draws the chat"); "" = optional.
    std::string required{};
};

// The server's model catalog as its presence stream reports it
// (HostUi::ModelCatalog).
struct ModelCatalogStatus {
    // The model-metadata fetches running on the server now -- a provider's
    // model listing, a metadata catalog's download, a price list -- by task
    // name, oldest first. Empty: none.
    std::vector<std::string> fetches;
    // Moves whenever a refresh that completed changed the model list
    // (ClientApi::ListModels' answer): a view showing the list fetches it
    // again then. Compare for change only; a new server starts again.
    std::uint64_t generation = 0;
};

// The host UI seam. The frame repaints only when the app's own state moved
// (the pump is event-driven), so a plugin whose data changed on its OWN thread
// -- a feed landing new totals, a picker's list arriving -- showed nothing
// until some unrelated event happened to redraw. RequestRedraw asks for the
// next frame. Thread-safe, never blocks, cheap (a counter bump); calling it
// with nothing new is harmless.
class HostUi {
public:
    virtual ~HostUi() = default;
    virtual void RequestRedraw() = 0;
    // A frame no later than `delay` from now -- for state that changes with
    // time and no event (a debounced reparse coming due). The earliest of
    // several requests wins. Any thread. (The default draws one now and none
    // at `delay`: a host without a timer; minimal's overrides it.)
    virtual void RequestRedrawAfter(std::chrono::milliseconds delay) {
        (void)delay;
        RequestRedraw();
    }
    // View control, by registered view id. Callable from any thread: each is
    // queued and applied on the UI thread before the next frame (in call
    // order). An id no view answers to is a no-op.
    // Shows a panel or a side view (and focuses it: a focused one holds the
    // keyboard) or opens a modal (replacing any other plugin modal) -- the
    // route a plugin's own /-command takes to its UI, so the user asked for
    // it. A side view replaces any other side view.
    virtual void ShowView(const std::string& view_id) = 0;
    // Hides a panel or a side view, or closes a modal if it is the one
    // showing.
    virtual void CloseView(const std::string& view_id) = 0;
    // Panels and side views only: show or hide. Showing does not take the
    // keyboard from the prompt (FocusPanel does) -- for a panel that appears
    // on its own.
    virtual void SetPanelVisible(const std::string& view_id, bool visible) = 0;
    // Panels and side views only, and only a visible one: it receives key
    // events next.
    virtual void FocusPanel(const std::string& view_id) = 0;

    // --- Reads: what the TUI knows. UI thread only (render, an event, a
    // view's OnShow), where the host's own state is consistent.

    // Every key binding in force -- core's actions and the plugin views' --
    // with what core says each does: its own vocabulary, the plugin view's
    // title for a view.
    virtual std::vector<KeyBindingInfo> KeyBindings() const = 0;
    // The /-commands the focused tab offers: the server's (for the tab's
    // project and session), the client's and the plugins', filtered as the
    // prompt's autocomplete filters them -- without a session only what
    // runs without one.
    virtual std::vector<CommandCatalogEntry> CommandCatalog() const = 0;
    // The themes there are to switch to (the themes dir's files, by name).
    virtual std::vector<std::string> ThemeNames() const = 0;
    // This plugin's own persisted state: what SaveState last stored, across
    // restarts (null when nothing was). A small JSON document per plugin in
    // the data dir; for preferences a view flips at run time. UI thread.
    // SaveState answers whether the state is now on disk, so a view never
    // claims "(saved)" for a preference the next start will not have.
    // (The defaults: nothing kept.)
    virtual nlohmann::json LoadState() const { return nullptr; }
    virtual bool SaveState(const nlohmann::json& state) {
        (void)state;
        return false;
    }
    // Every client plugin the TUI found, loaded or not. (The default: none.)
    virtual std::vector<ClientPluginInfo> ClientPlugins() const { return {}; }
    // Raw bytes to the terminal the TUI draws on: a control sequence no
    // frame expresses (chat-view's OSC 52 clipboard). UI thread, from an
    // event or action -- never while rendering -- so they go out between
    // frames. False when the bytes could not all be written, or there is no
    // terminal. (The default: none.)
    virtual bool WriteToTerminal(std::string_view bytes) {
        (void)bytes;
        return false;
    }
    // While a panel renders (its component's Render): the rows its content
    // gets in this frame -- its share of what the terminal leaves, at most
    // ui.json's panel_height; for a side view, the side column's height. A
    // panel taller than that is scrolled to its focused row; one that draws
    // only what fits (the list widget) keeps its header in view. 0 outside a
    // panel's render. (The default: unknown.)
    virtual int PanelRows() const { return 0; }
    // The columns of the frame's main column -- the tab body, the panels and
    // the prompt editor -- in the frame being drawn (or the last one): the
    // terminal's width, less a side view docked beside them. What a plugin
    // that sizes text itself (the editor's wrap, a start view's art) fits
    // to. 0 = unknown (no frame yet; the default): the terminal's width.
    virtual int MainColumns() const { return 0; }
    // When the TUI last took a key (a mouse event or a frame wake-up is
    // none), wherever it went -- the prompt editor, a panel, a modal. What a
    // modal that must not take a sentence's next key as its answer reads
    // when it appears: the keys typed before it went elsewhere, unseen by
    // it. Steady clock; UI thread, like the other reads. (The default: none
    // known.)
    virtual std::optional<std::chrono::steady_clock::time_point> LastKeyAt() const {
        return std::nullopt;
    }
    // Every tab and its tool calls. Never null. (The default: no tabs.)
    virtual std::shared_ptr<const TabActivitySnapshot> Activity() const {
        static const auto kNone = std::make_shared<const TabActivitySnapshot>();
        return kNone;
    }
    // The server's model catalog: what it is fetching now, and its
    // generation. A change asks for a frame by itself (RequestRedraw is not
    // needed). Cheap: a copy. (The default: nothing fetching, generation 0.)
    virtual ModelCatalogStatus ModelCatalog() const { return {}; }
};

// --- Host actions -------------------------------------------------------------

// What a plugin asks the TUI to do, instead of touching its state: verbs on
// the host's own model. Callable from any thread; each is queued and applied
// on the UI thread before the next frame, in call order. A verb whose target
// is gone by then (no tab) does nothing.
class HostActions {
public:
    virtual ~HostActions() = default;
    // Replaces the focused tab's prompt with `text`, the caret at its end
    // (the commands overlay's pick: "/name ", ready for arguments).
    virtual void InsertPrompt(const std::string& text) = 0;
    // Switches the UI theme to `name` (themes/<name>.json) and remembers it
    // for the next start; a theme that fails to load changes nothing and
    // says why in the focused tab's notice.
    virtual void SetTheme(const std::string& name) = 0;

    // The tab's desired agent preset / model -- what its next message runs
    // with (a sessionless tab's session is created on it; a sessioned one
    // converges at the next turn), with the tab notice saying so. Lands on
    // the focused tab, or a fresh one on the empty app. Each also continues
    // a first message that was waiting on the choice ("agents" / "models"
    // views opened for it).
    virtual void ChooseAgent(const std::string& name) = 0;
    virtual void ChooseModel(const std::string& ref) = 0;
    // Back to the default model; `default_ref` is the server's name for it
    // (ListModelsResponse::default_model), shown until the session confirms.
    virtual void ChooseDefaultModel(const std::string& default_ref) = 0;
    // Back to the default agent preset; `default_name` is the server's name
    // for it (ListAgentPresetsResponse::default_agent_preset). The project's
    // remembered pick follows the default from then on, and so does a
    // sessionless tab's create; a sessioned tab switches to `default_name`
    // at its next turn.
    virtual void ChooseDefaultAgent(const std::string& default_name) = 0;
    // The focused session's subagent model: a `<provider>/<model>` ref, or
    // "inherit" (children run the parent's model).
    virtual void SetSubagentModel(const std::string& ref) = 0;

    // A fresh tab without a session (its first message creates one), focused.
    virtual void NewTab() = 0;
    // Opens a stored session in a tab and focuses it: attached when it is
    // live (`is_live`, as the session list said), resumed from its
    // transcript otherwise. A session already open in a tab just focuses it.
    virtual void OpenSession(const std::string& session_id, bool is_live) = 0;
    // Shows `session_id` -- a run of the focused tab's unit (a subagent, a
    // session under it) -- in that tab's chat: attached when it is live, its
    // transcript when it is stored (a message sent there resumes it). A
    // session outside the focused unit opens in its own unit's tab.
    virtual void SelectMember(const std::string& session_id) = 0;
    // Opens `session_id` -- a run of the focused tab's unit, not its root --
    // in a tab of its own right after the unit's, sharing its stream, and
    // focuses it. (The defaults: nothing.)
    virtual void PopOut(const std::string& session_id) { (void)session_id; }
    // Interrupts `session_id`'s running turn (its queued messages with it),
    // a session of the focused tab's unit -- its root too: attached first
    // when the TUI holds no stream to it. A stored one has nothing to stop.
    virtual void StopMember(const std::string& session_id) { (void)session_id; }
    // Ends `session_id`, a session of the focused tab's unit (its root
    // too), for good (EndSession TERMINATE: the server ends the runs it owns
    // with it). Its transcript stays; a message sent there resumes it. Ask
    // first.
    virtual void TerminateMember(const std::string& session_id) { (void)session_id; }

    // Turns client plugin `id` (ClientPluginInfo::id) on or off in
    // client-plugins.json, for the next TUI start; the focused tab's notice
    // says what happened. Refused for a plugin the TUI cannot start without
    // (ClientPluginInfo::required), or when the file cannot be read or
    // written. `done` (optional) learns the outcome on the UI thread: "" when
    // the file now says `enabled`, else why not -- an action is queued, so a
    // view that opened over the tabs cannot see the notice it posts.
    virtual void SetClientPluginEnabled(const std::string& id, bool enabled,
                                        std::function<void(const std::string& refusal)> done) = 0;
};

// What a plugin may raise or clear. Core event derivation (the Waiting '!') is
// the default source; a plugin raise adds to it, holding the mark until
// cleared (clearing takes away only the raise, never core's), and the glyph
// is the same '!': the only color-independent signal, whatever raised it.
//
// By session id; "" names no session and is ignored. One mark per session,
// shared by every plugin: a clear clears another plugin's raise too. Any
// thread. Implemented by the host over a shared attention state block;
// handed to plugins in the registration context.
class AttentionSink {
public:
    virtual ~AttentionSink() = default;
    virtual void RaiseTab(const std::string& session_id) = 0;
    virtual void ClearTab(const std::string& session_id) = 0;
};

// --- The sanctioned data path ------------------------------------------------

// Implemented by the host over SessionClient. Declared here so the ABI names
// the capability, not the transport. A view or chat surface NEVER opens its
// own connection; the host owns the channel.
class ClientApi {
public:
    virtual ~ClientApi() = default;

    struct MessagePage {
        std::vector<v1::StoredMessage> messages;  // descending by seq
        bool has_more = false;
        // The compactions that ran at one of this page's seqs, ascending by
        // at_seq (GetMessagesResponse.compactions, verbatim).
        std::vector<v1::CompactionEvent> compactions;
        // The session is a run record: its transcript was purged (retention),
        // which is why the page is empty.
        bool pruned = false;
    };

    // Keyset page over the session transcript -- the same call, cursor
    // semantics and bound core's scrollback uses (nullopt cursor = newest
    // page). Bounded like core's own refresh (2 s deadline). Blocking, like
    // ListModels. nullopt return: the call failed or timed out -- a transient
    // condition, not an error to surface. `limit` <= 0: the server's page
    // size; the server caps any larger one at its own maximum.
    virtual std::optional<MessagePage> GetMessages(const std::string& session_id,
                                                   std::optional<std::int64_t> before_seq,
                                                   int limit) = 0;

    // The generic plugin channel (docs/EXTENSIBILITY.md 2.5, 4.3 ruling 3):
    // a plugin's OWN data path, plugin-owned JSON both ways. `plugin_name`
    // names the server-side pair; core transports and never interprets.

    // One call, one JSON answer. Blocking, like ListModels. nullopt: refused,
    // unknown pair, or endpoint failure -- the transport-level conditions.
    // Plugin-level errors are plugin-owned JSON, not this nullopt.
    virtual std::optional<std::string> PluginCall(const std::string& plugin_name,
                                                  const std::string& method,
                                                  const std::string& json_payload) = 0;

    // The models the server can run: every configured or discovered
    // `<provider>/<model>` ref, and the default when there is one.
    // `refresh_discovery` re-fetches every discovering provider's catalog
    // first -- seconds, not milliseconds. Blocking: call it from a worker
    // (TaskWorker), never the UI thread. nullopt: the call failed, and
    // `error` (when given) says why, for the plugin to show.
    virtual std::optional<v1::ListModelsResponse> ListModels(bool refresh_discovery,
                                                             std::string* error) = 0;

    // The agent presets for this client's project, and the default when
    // there is one. Blocking, like ListModels.
    virtual std::optional<v1::ListAgentPresetsResponse> ListAgentPresets(std::string* error) = 0;

    // This client's project directory: the client's working directory, the
    // root NEW sessions are created with and ListSessions/ListAgentPresets
    // scope to. A resumed session keeps the root it was created with, which
    // may differ. "" when unknown -- a deleted cwd, or a host without one.
    // Cheap and non-blocking: no server call, so known even while
    // disconnected.
    virtual std::string ProjectRoot() const { return {}; }

    // One page of the stored sessions -- this client's project's, or every
    // project's -- newest first: top-level ones, or the children or group
    // members the query names. `before_*` is the keyset
    // cursor: the previous page's ListSessionsResponse.next_cursor (unset =
    // the first page). A response without next_cursor is the last page; a
    // page's length says nothing (filters apply before the page is cut).
    // Every filter is server-side, so a page holds only matching rows.
    // Blocking, like ListModels.
    struct SessionQuery {
        bool include_all_dirs = false;
        int limit = 0;  // 0: the server's page size
        std::optional<std::int64_t> before_updated_at;
        std::optional<std::string> before_id;
        // The picker's top level: a launched run and a group member fold
        // under their launcher or group (in their own project).
        bool roots_only = false;
        // One run group's members, from any project (include_all_dirs is
        // implied).
        std::string group_id;
        // The direct children of this session -- the subagents it spawned
        // and the runs its processes launched -- from any project
        // (include_all_dirs is implied).
        std::string children_of;
        // Only these live states (SessionSummary.live_state; NOT_LIVE =
        // stored rows), last-turn outcomes, and agent presets. Empty = any;
        // OR within one, AND across them. An UNSPECIFIED value or an empty
        // preset name is refused (the call fails with the server's reason).
        std::vector<v1::SessionLiveState> live_states;
        std::vector<v1::SessionOutcome> outcomes;
        std::vector<std::string> agent_presets;
        // One unit, from any project (include_all_dirs is implied): this
        // session and every session under it, at any depth -- a unit's
        // members in one listing instead of a children_of walk per level.
        std::string root_session_id;
    };
    virtual std::optional<v1::ListSessionsResponse> ListSessions(const SessionQuery& query,
                                                                 std::string* error) = 0;
    // Deletes a stored session (its transcript, its subagents' and the runs
    // it launched), permanently. Blocking. False, with `error`, when the
    // server refused -- a set with anything open in it stays.
    virtual bool DeleteSession(const std::string& session_id, std::string* error) = 0;

    // --- session management (retention classes, run groups) ---------------
    // Defaulted: a host without them answers "unavailable", and a view
    // degrades to the plain list. The three that return a wire type are
    // defined in client core (host_seams.cpp): an optional of one needs the
    // complete type, which this header only forward-declares.

    // The retention classes the server defines, keep first: name -> seconds
    // (-1 kept forever, 0 purged when the session ends). Blocking.
    virtual std::optional<v1::ListRetentionClassesResponse> RetentionClasses(std::string* error);
    // Sets a session's retention class (a subagent: its root's). The row as
    // it now stands. Blocking.
    virtual std::optional<v1::SessionSummary> SetSessionRetention(
        const std::string& session_id, const std::string& retention_class, std::string* error);
    // This client's project's run groups (every project's with
    // include_all_dirs), newest activity first. Blocking.
    virtual std::optional<v1::ListGroupsResponse> ListGroups(bool include_all_dirs,
                                                             std::string* error);
    // A group's class, and every member's. Blocking.
    virtual bool SetGroupRetention(const std::string& group_id, const std::string& retention_class,
                                   std::string* error) {
        (void)group_id;
        (void)retention_class;
        if (error != nullptr) *error = "groups are not available";
        return false;
    }
    // Deletes every member of a group (the group's record stays). Blocking.
    virtual bool DeleteGroup(const std::string& group_id, std::string* error) {
        (void)group_id;
        if (error != nullptr) *error = "groups are not available";
        return false;
    }

    // Streams the subscription to `on_payload` on the CALLING thread (blocking
    // until the server closes the stream or the callback returns false).
    // Tri-state outcome: kCancelled = stopped on this side -- the callback
    // returned false, or the client is shutting down (a subscription it
    // swept, or one asked for after): nothing to retry; kEnded = the server
    // closed a live subscription; kError = refused or transport death (the
    // host logs the status).
    virtual SubscribeOutcome PluginSubscribe(
        const std::string& plugin_name, const std::string& method,
        const std::string& json_payload,
        const std::function<bool(const std::string&)>& on_payload) = 0;
};

// --- Focus context (which tab/session the user is looking at) ---------------

// Status segments receive their render-time session id as a Render argument;
// COMPONENTS (panel views, chat surfaces) are self-contained and have no
// other route to it. This is that route -- the focused/summary split a
// session-aware panel needs, and the display-name lookup the .rpc channel
// cannot answer (names are client-side tab state, not server data).
//
// Null in the registration context = the host does not offer the seam (a
// test exercising other registries, or a host built before the seam): a
// plugin treats that as "no focus knowledge" -- degraded content, not an
// error -- the same rule `attention` and `client_api` follow.
//
// THREADING: callable from any thread (a plugin's background poller reads
// focus between fetches and refetches when it changed). Cheap and
// non-blocking: the host answers from in-memory state, never over the wire
// -- under the host's own locks, so never call it holding a lock of yours
// that a host callback (a redraw, a render) may also take.
struct TabInfo {
    std::string tab_id{};        // the UI's tab handle (AppState's tab id)
    std::string session_id{};    // the member its chat shows; "" while the tab has no session
    // The SHOWN session's name ("" until it is named) -- not the unit's, as
    // TabActivity::display_name is: a tab showing a member names the member.
    std::string display_name{};
    // What its session runs with -- "<provider>/<model>" and the preset's
    // name, as last reported; "" while unknown. A chooser marks the current one.
    std::string model{};
    std::string agent_preset{};
    // The chat pane its chat shows: the id ChatSurface::Make named the pane
    // with (one per session shown, whichever tabs show it).
    std::string view_id{};
};

class FocusProvider {
public:
    virtual ~FocusProvider() = default;

    // The focused tab's session id: "" when no tab is focused or the focused
    // tab has no session yet.
    virtual std::string FocusedSessionId() const = 0;

    // Every open tab, focused first, in the host's own render order;
    // sessionless tabs included (their session_id is "").
    virtual std::vector<TabInfo> Tabs() const = 0;
};

// --- Observers (typed host events) -------------------------------------------

// A tab's session metadata as merged so far (a partial re-emit never blanks a
// field): what OnSessionMetadata reports when any of it changes.
struct SessionMetadata {
    std::string name;
    std::string model;
    std::string agent_preset;
    std::string permission_mode;
    bool operator==(const SessionMetadata&) const = default;
};

// What happened in the host, pushed instead of polled: a plugin that tracked
// focus by scanning Tabs() on a heartbeat (or by noticing which session a
// status segment was asked to render) reacts to the event instead.
//
// THREADING: every call arrives on the UI thread, between frames, in the
// order the host observed the changes -- never concurrently with another
// observer call. Keep them cheap (they delay the next frame); hand anything
// slow to the plugin's own thread. Events are derived from the host's state
// between frames, so two changes inside one frame arrive together, still in
// order. A throw is contained and logged; an observer that keeps throwing is
// disabled. Every method has a no-op default -- override what you need.
class Observer {
public:
    virtual ~Observer() = default;

    // A tab appeared (its session_id may still be "": a tab gets its session
    // on its first message -- OnFocusChanged / OnSessionMetadata report it).
    virtual void OnTabOpened(const TabInfo& tab) { (void)tab; }
    // A tab closed; `tab` as last seen (its session, if it had one).
    virtual void OnTabClosed(const TabInfo& tab) { (void)tab; }
    // The focused tab changed, or the focused tab's session did. All fields
    // "" when no tab is focused.
    virtual void OnFocusChanged(const TabInfo& focused) { (void)focused; }
    // A turn began on `tab`'s session (a submit, or a server-started turn).
    virtual void OnTurnStarted(const TabInfo& tab) { (void)tab; }
    // That turn ended: `completed` false when it died (an error, the session
    // ending) rather than completing (any stop reason, cancellation included).
    virtual void OnTurnCompleted(const TabInfo& tab, bool completed) {
        (void)tab;
        (void)completed;
    }
    // `tab`'s session metadata changed (also once when first known).
    virtual void OnSessionMetadata(const TabInfo& tab, const SessionMetadata& metadata) {
        (void)tab;
        (void)metadata;
    }
    // The sessions in `tab`'s unit -- its root and the runs it owns, or a
    // group's members -- number `sessions` now: reported when the count
    // changes, and once when a tab opens with more than one.
    virtual void OnUnitMembers(const TabInfo& tab, int sessions) {
        (void)tab;
        (void)sessions;
    }
};

}  // namespace minimal::client::plugins
