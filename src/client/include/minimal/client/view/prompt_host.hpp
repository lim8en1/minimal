#pragma once

// Core's side of the prompt editor slot (registries.hpp PromptEditorFactory):
// the app-scoped submitted-line timeline, one editor instance per tab swapped
// in for the focused tab, and the @-mention RPC behind
// PromptEditorHost::Mentions. The editor itself is a plugin (bundled:
// prompt-editor).

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>

#include "minimal/client/command_catalog.hpp"
#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/state.hpp"

namespace minimal::client {

// Submitted-line recall, APP-scoped by design -- "what did I just type",
// regardless of which tab it went to: one shared timeline is what keeps
// up-arrow continuity when a user fires the same command across sessions.
// Each editor keeps its own browse position into it (a sequence number).
class PromptHistory final : public plugins::PromptTimeline {
public:
    const std::vector<std::string>& Entries() const override { return entries_; }
    std::uint64_t FirstSeq() const override { return first_seq_; }
    // Keeps what HistoryLine allows of `line` (credential-bearing command
    // arguments are dropped, judged against the catalog SetCatalog gave),
    // skips a repeat of the newest entry, and bounds the timeline.
    void Record(const std::string& line) override;

    // The catalog Record judges command lines against; unset = every
    // command line with arguments is kept as its bare name.
    void SetCatalog(CommandCatalogSource catalog) { catalog_ = std::move(catalog); }

    // Keeps the timeline across launches: loads `path` (a JSON array of
    // lines) now, and every Record() rewrites it atomically -- the newest
    // entries up to kMaxPromptHistoryFileBytes. Never set (the default):
    // memory only. A missing file starts empty; an unreadable (or over-cap)
    // one also starts empty and turns persistence off for the run, so it is
    // never overwritten with this run's lines alone. A failed write is
    // logged, not fatal. The loaded lines go ahead of what is held already,
    // so a browse position taken before the call may name another line: the
    // TUI calls it once, at startup, before any is.
    void PersistTo(std::filesystem::path path);

private:
    void Save() const;
    std::vector<std::string> entries_;
    std::uint64_t first_seq_ = 0;
    CommandCatalogSource catalog_;
    std::filesystem::path persist_path_;
};

// One prompt editor per tab, made by the slot's factory on the tab's first
// resolution and dropped with the tab. "" is the PRE-TAB editor (the frame
// before any tab exists): typing there goes through the same submit paths,
// which open a tab on submit. A factory that throws or answers null leaves
// that tab without an editor: logged once, and not retried until the tab is
// forgotten -- every render and key resolves the editor, so a retry ran the
// failing plugin code (and logged) at frame rate.
// Loop thread, except WantsFrames (the redraw pump; the mutex exists for it).
// No plugin code runs under mtx_: the factory, Claims and WantsFrames are
// called with it released, since plugin code may reach back into the host
// (and so into Editor()) or take its own locks.
class PerTabPromptEditors {
public:
    using Build = std::function<std::unique_ptr<plugins::PromptEditor>()>;
    void SetBuilder(Build build);

    // The tab's editor and its component (copied out), built on first use;
    // both empty when it cannot be built. A caller holding the copy keeps the
    // editor -- and the state it owns -- alive through a ForgetTab its own
    // call triggers: a command that closes its own tab (/detach-session) is
    // submitted from inside the editor's OnEvent.
    struct Entry {
        std::shared_ptr<plugins::PromptEditor> editor;
        ftxui::Component component;
    };
    Entry Live(const std::string& tab);
    // The tab's editor component, built on first use.
    ftxui::Component Resolve(const std::string& tab);
    // The tab's editor, built on first use; null when it cannot be built.
    plugins::PromptEditor* Editor(const std::string& tab);
    // Core's own calls into the tab's editor (building it on first use),
    // contained like the host's: a throw is logged and the call does nothing.
    // DraftEmpty: no editor reads as empty, a throw as not empty (nothing
    // is assumed free to overwrite). RestoreDraft sets the text only over an
    // empty draft.
    bool DraftEmpty(const std::string& tab);
    void SetText(const std::string& tab, const std::string& text);
    void RestoreDraft(const std::string& tab, const std::string& text);
    void FocusLost(const std::string& tab);
    // Whether the tab's editor exists already (a peek: never builds).
    bool Built(const std::string& tab) const;
    // The pump thread's read of the focused tab's editor. Never builds.
    // Holds pin_mtx_ (not mtx_) across the call, so ForgetTab cannot destroy
    // the editor under it.
    bool WantsFrames(const std::string& tab) const;
    // Whether the tab's editor claims `event` ahead of the key bindings.
    // Never builds: an unbuilt editor claims nothing. A throwing editor
    // claims nothing either (fail open): the key goes on to the bindings, so
    // an editor that throws on every key cannot trap the user.
    bool Claims(const std::string& tab, const ftxui::Event& event);
    // Whether building the tab's editor failed (a peek: never builds).
    bool Failed(const std::string& tab) const;
    // Tab close: drops the editor, or the failure. The "" pre-tab entry is
    // never forgotten.
    void ForgetTab(const std::string& tab);

private:
    // Live's body: builds OUTSIDE mtx_, and takes mtx_ itself.
    Entry EntryFor(const std::string& tab);

    mutable std::mutex mtx_;
    // Held by the pump across its WantsFrames call and taken (alone) by
    // ForgetTab before it lets a dropped editor go. Never held with mtx_
    // except pin_mtx_ -> mtx_ in WantsFrames.
    mutable std::mutex pin_mtx_;
    std::map<std::string, Entry> entries_;
    std::set<std::string> failed_;
    // Tabs whose factory is running: a factory that resolves its own tab
    // gets nothing rather than recursing, and a ForgetTab meanwhile drops
    // the tab from here, so the finished build is discarded.
    std::set<std::string> building_;
    Build build_;
};

// A stable component in the frame that is always the FOCUSED tab's editor,
// resolved live at render and event time (FTXUI binds an input's text by
// pointer at construction, so one editor can never follow tab switches).
ftxui::Component MakePerTabPromptEditor(PerTabPromptEditors& tabs,
                                        std::function<std::string()> focused_tab);

// PromptEditorHost::Mentions' shape: nullopt = still waiting, ask again next
// frame; a value (possibly empty) = the answer, handed out once.
using MentionSuggestor =
    std::function<std::optional<std::vector<std::string>>(const std::string& prefix)>;

// Per-tab in-flight slots for the @-mention suggest RPC. One slot per tab: a
// single shared slot let a second tab's query overwrite the first before its
// answer was consumed, and the staleness guard then dropped that answer.
// Cross-thread: the loop thread calls Poll, AppState's RPC worker Complete;
// one mutex guards the map and every slot.
class MentionQuerySlots {
public:
    using Clock = std::chrono::steady_clock;

    struct Polled {
        enum class Kind {
            kSubmit,    // the slot was (re)armed: the caller asks the server now
            kWaiting,   // an asked query is in flight: poll again next frame
            kAnswer,    // `answer` is the query's result, handed out once
        };
        Kind kind = Kind::kWaiting;
        std::vector<std::string> answer;
        std::uint64_t query = 0;   // kSubmit: what the answer's Complete names
    };

    // The first call for a (tab, scope, prefix) arms the slot and says
    // kSubmit; later calls with the SAME scope and prefix say kWaiting while
    // in flight, then kAnswer once Complete ran. A DIFFERENT scope (the
    // session or project the query is asked in) or prefix supersedes (its
    // late answer is dropped by Complete's guard) and arms anew. Only kSubmit
    // asks for a request: every waiting frame resubmitting queued an RPC per
    // frame. A query still unanswered kMentionQueryRetryAfter after it was
    // armed is asked again, as the same query: its job is droppable, and an
    // evicted one never answers.
    Polled Poll(const std::string& tab, const std::string& scope, const std::string& prefix,
                Clock::time_point now = Clock::now());
    // The RPC worker's answer to `query` (Polled::query) for `tab`: recorded
    // only while that very query is still in flight -- a duplicate, a late
    // answer to one already consumed, superseded or forgotten, re-arms
    // nothing. Keyed by prefix alone, another scope's answer to the same
    // prefix (the tab's shown member changed, a sessionless tab got its
    // session) was taken for this one.
    void Complete(const std::string& tab, std::uint64_t query, std::vector<std::string> paths);
    // Tab close.
    void Forget(const std::string& tab);

private:
    struct Slot {
        std::string scope;
        std::string prefix;
        std::uint64_t query = 0;
        bool in_flight = false;
        bool ready = false;
        Clock::time_point armed_at{};
        std::vector<std::string> result;
    };

    mutable std::mutex mtx_;
    std::map<std::string, Slot> slots_;
    std::uint64_t next_query_ = 0;
};

// The TUI's MentionSuggestor: per-tab slots in front of AppState's async
// SuggestPaths RPCs, for the focused tab. A sessioned tab queries by session
// (the server resolves the root); a sessionless one scopes to
// `session_root_fallback`'s answer.
MentionSuggestor MakeMentionSuggestor(
    AppState* app, MentionQuerySlots& slots,
    std::function<std::string(const std::string& session_id)> session_root_fallback);

}  // namespace minimal::client
