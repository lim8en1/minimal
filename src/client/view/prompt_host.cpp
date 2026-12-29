#include "minimal/client/view/prompt_host.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <system_error>

#include <ftxui/dom/elements.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/config_file_io.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"

namespace minimal::client {

namespace {

// What of a submitted line the history may keep. A /-command whose
// arguments may carry a credential (CommandCatalogEntry::sensitive_args) is
// kept as its bare name, and so is any /-command the catalog does not list:
// the history is persisted in plaintext. Fail closed: until the server's
// list lands the catalog holds only the client's own entries, so a
// `/secret set <name> <value>` typed then reads as unknown -- and keeping
// an unknown command's arguments wrote that value to disk.
std::string HistoryLine(const std::string& line, const CommandCatalogSource& catalog) {
    if (line.empty() || line.front() != '/') return line;
    // The command splitter's separator (SplitCommand: std::isspace), or a
    // \v or \r after the name kept the whole line.
    const auto end = static_cast<std::size_t>(
        std::find_if(line.begin(), line.end(),
                     [](unsigned char c) { return std::isspace(c) != 0; }) -
        line.begin());
    if (end == line.size()) return line;
    const std::string name = line.substr(1, end - 1);
    const auto entries = catalog != nullptr ? catalog() : nullptr;
    if (entries == nullptr) return "/" + name;
    for (const auto& entry : *entries) {
        if (entry.name == name) return entry.sensitive_args ? "/" + name : line;
    }
    return "/" + name;
}

// Plugin code on every key and every pump tick: a throw is logged and the
// call answers false (not claimed, not consumed, nothing armed) -- that one
// call dropped, never the TUI. Fail open on purpose: the key then goes on to
// core's bindings (Ctrl+C, Escape), so an editor that throws on every key
// leaves the user a way out instead of swallowing the keyboard.
template <typename Call>
bool GuardEditor(const char* what, const Call& call) {
    try {
        return call();
    } catch (const std::exception& error) {
        common::DefaultLogger().error("prompt editor: {} threw: {}", what, error.what());
    } catch (...) {
        common::DefaultLogger().error("prompt editor: {} threw a non-standard exception", what);
    }
    return false;
}

}  // namespace

// --- PromptHistory -----------------------------------------------------------

void PromptHistory::Record(const std::string& submitted) {
    const std::string line = HistoryLine(submitted, catalog_);
    // Skip a consecutive duplicate of the last entry -- repeatedly
    // submitting the same line, or repeating what recall just brought back,
    // should not grow the list every time.
    if (!entries_.empty() && entries_.back() == line) return;
    entries_.push_back(line);
    // Bounded. A browse position is a sequence number (PromptTimeline), so a
    // front trim moves FirstSeq and no editor's position needs fixing up.
    if (entries_.size() > kMaxPromptHistoryEntries) {
        const std::size_t trimmed = entries_.size() - kMaxPromptHistoryEntries;
        entries_.erase(entries_.begin(), entries_.begin() + static_cast<long>(trimmed));
        first_seq_ += trimmed;
    }
    Save();
}

void PromptHistory::PersistTo(std::filesystem::path path) {
    // Not exists(): a stat error read as "no file", and the first submit then
    // replaced the user's history with this run's lines.
    auto read = common::ReadFile(path, kMaxPromptHistoryReadBytes);
    if (read.status == common::ReadFileResult::Status::kNotFound ||
        (read.ok() && read.contents.empty())) {
        persist_path_ = std::move(path);   // nothing there to lose
        return;
    }
    const auto doc = read.ok()
                         ? nlohmann::json::parse(read.contents, nullptr, /*allow_exceptions=*/false)
                         : nlohmann::json(nlohmann::json::value_t::discarded);
    if (!doc.is_array()) {
        // There but unreadable, over the cap, or not a history: recall stays
        // per-run, and the file is left alone -- armed, the next submit
        // overwrote it with this run's lines only.
        common::DefaultLogger().warn(
            "prompt history {} could not be read as a history; not persisting this run",
            path.string());
        return;
    }
    persist_path_ = std::move(path);
    std::vector<std::string> loaded;
    for (const auto& line : doc) {
        if (line.is_string()) loaded.push_back(line.get<std::string>());
    }
    // Loaded lines come BEFORE anything recorded this run, under the same
    // entry bound Record keeps.
    entries_.insert(entries_.begin(), loaded.begin(), loaded.end());
    if (entries_.size() > kMaxPromptHistoryEntries) {
        entries_.erase(entries_.begin(),
                       entries_.begin() + static_cast<long>(entries_.size() - kMaxPromptHistoryEntries));
    }
}

void PromptHistory::Save() const {
    if (persist_path_.empty()) return;
    // The newest entries_ that fit the byte budget, oldest first on disk. An
    // entry over the whole budget is left out on its own: the scan stopped
    // at it, so one huge line saved an empty history, and kept doing so
    // until it left the entry window.
    std::size_t bytes = 0;
    std::vector<std::size_t> kept;
    for (std::size_t i = entries_.size(); i > 0; --i) {
        const std::size_t size = entries_[i - 1].size();
        if (size > kMaxPromptHistoryFileBytes) continue;
        if (bytes + size > kMaxPromptHistoryFileBytes) break;
        bytes += size;
        kept.push_back(i - 1);
    }
    nlohmann::json doc = nlohmann::json::array();
    for (auto it = kept.rbegin(); it != kept.rend(); ++it) doc.push_back(entries_[*it]);
    // Owner-only: it is what the user typed, verbatim -- a pasted token
    // included -- and 0644 let every local account read it.
    if (!common::write_owner_only_file(
             persist_path_, doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))
             .ok) {
        common::DefaultLogger().warn("prompt history: could not write {}",
                                     persist_path_.string());
    }
}


// --- PerTabPromptEditors -----------------------------------------------------

void PerTabPromptEditors::SetBuilder(Build build) { build_ = std::move(build); }

PerTabPromptEditors::Entry PerTabPromptEditors::EntryFor(const std::string& tab) {
    {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(tab);
        if (it != entries_.end()) return it->second;
        if (!build_ || failed_.count(tab) != 0 || building_.count(tab) != 0) return {};
        building_.insert(tab);
    }
    // Plugin code, run with mtx_ released (it may reach back into Editor()):
    // a throw (or a null editor) leaves the tab without one -- logged once,
    // never fatal, not retried until the tab is forgotten.
    Entry entry;
    bool built = false;
    try {
        entry.editor = build_();
        if (entry.editor != nullptr) entry.component = entry.editor->component();
        built = entry.editor != nullptr && entry.component != nullptr;
        if (!built) common::DefaultLogger().error("prompt editor: the factory made no editor");
    } catch (const std::exception& error) {
        common::DefaultLogger().error("prompt editor: building one threw: {}", error.what());
    } catch (...) {
        common::DefaultLogger().error("prompt editor: building one threw");
    }
    {
        std::lock_guard lock(mtx_);
        if (building_.erase(tab) != 0) {
            if (built) return entries_.emplace(tab, std::move(entry)).first->second;
            failed_.insert(tab);
        }
    }
    // Failed, or forgotten while it was being built: whatever was made is
    // released here, with the lock dropped (a destructor is plugin code too).
    return {};
}

PerTabPromptEditors::Entry PerTabPromptEditors::Live(const std::string& tab) {
    return EntryFor(tab);
}

ftxui::Component PerTabPromptEditors::Resolve(const std::string& tab) {
    return EntryFor(tab).component;
}

plugins::PromptEditor* PerTabPromptEditors::Editor(const std::string& tab) {
    // Loop thread: the map keeps the editor alive until ForgetTab, which runs
    // on this thread too.
    return EntryFor(tab).editor.get();
}

bool PerTabPromptEditors::DraftEmpty(const std::string& tab) {
    const auto live = EntryFor(tab);
    if (live.editor == nullptr) return true;
    return GuardEditor("Text", [&] { return live.editor->Text().empty(); });
}

void PerTabPromptEditors::SetText(const std::string& tab, const std::string& text) {
    const auto live = EntryFor(tab);
    if (live.editor == nullptr) return;
    GuardEditor("SetText", [&] {
        live.editor->SetText(text);
        return true;
    });
}

void PerTabPromptEditors::RestoreDraft(const std::string& tab, const std::string& text) {
    const auto live = EntryFor(tab);
    if (live.editor == nullptr) return;
    GuardEditor("RestoreDraft", [&] {
        if (live.editor->Text().empty()) live.editor->SetText(text);
        return true;
    });
}

void PerTabPromptEditors::FocusLost(const std::string& tab) {
    const auto live = EntryFor(tab);
    if (live.editor == nullptr) return;
    GuardEditor("OnFocusLost", [&] {
        live.editor->OnFocusLost();
        return true;
    });
}

bool PerTabPromptEditors::Built(const std::string& tab) const {
    std::lock_guard lock(mtx_);
    return entries_.count(tab) != 0;
}

bool PerTabPromptEditors::WantsFrames(const std::string& tab) const {
    // pin_mtx_, not mtx_, across the plugin call: ForgetTab waits on it before
    // letting the editor go, and the loop thread's own editor calls (which
    // may reach back into Editor() and so mtx_) never wait on it.
    std::lock_guard pin(pin_mtx_);
    const plugins::PromptEditor* editor = nullptr;
    {
        std::lock_guard lock(mtx_);
        // find, not EntryFor: a tab the pump peeked at must not have an
        // editor built for it from another thread; absent means "nothing
        // armed".
        const auto it = entries_.find(tab);
        if (it == entries_.end()) return false;
        editor = it->second.editor.get();
    }
    return GuardEditor("WantsFrames", [&] { return editor->WantsFrames(); });
}

bool PerTabPromptEditors::Claims(const std::string& tab, const ftxui::Event& event) {
    std::shared_ptr<plugins::PromptEditor> editor;
    {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(tab);
        if (it == entries_.end()) return false;
        editor = it->second.editor;
    }
    // Outside the lock, like every other loop-thread editor call: plugin code
    // may reach back into the host (and so into Editor()). The copy keeps the
    // editor alive through a ForgetTab that code triggers.
    return GuardEditor("Claims", [&] { return editor->Claims(event); });
}

bool PerTabPromptEditors::Failed(const std::string& tab) const {
    std::lock_guard lock(mtx_);
    return failed_.count(tab) != 0;
}

void PerTabPromptEditors::ForgetTab(const std::string& tab) {
    // The "" (pre-tab) entry is never forgotten -- it IS the app's no-tab
    // editor.
    if (tab.empty()) return;
    Entry dropped;
    {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(tab);
        if (it != entries_.end()) {
            dropped = std::move(it->second);
            entries_.erase(it);
        }
        failed_.erase(tab);
        building_.erase(tab);
    }
    // A pump WantsFrames that found the editor before the erase may still be
    // inside it: wait that out, then let it go -- here, on the loop thread.
    { std::lock_guard pin(pin_mtx_); }
}

// The per-tab editor host. A ComponentBase subclass, NOT a
// Renderer+CatchEvent composition -- for the reason modal_host.cpp
// documents at length: a plain composition never registers the swapped-in
// child as a real ftxui child, so Focusable()/ActiveChild() fall back to
// ComponentBase's defaults (no children), Focused() is false along the whole
// container chain above, and every keystroke is dropped before it can reach
// the editor. Overriding the pair to defer to the LIVE slot is what keeps
// the host (and therefore the editor, and therefore the Input) visible to
// ftxui's own focus machinery.
class PerTabEditorHost : public ftxui::ComponentBase {
public:
    PerTabEditorHost(PerTabPromptEditors& tabs, std::function<std::string()> focused_tab)
        : tabs_(tabs), focused_tab_(std::move(focused_tab)) {}

private:
    ftxui::Component resolve() { return tabs_.Resolve(focused_tab_()); }

    ftxui::Element OnRender() override {
        const std::string tab = focused_tab_();
        const auto live = tabs_.Live(tab);
        if (live.component) {
            // Plugin code at frame rate, contained like its other calls: a
            // throw costs this frame's editor row, never the TUI.
            ftxui::Element rendered;
            GuardEditor("Render", [&] {
                rendered = live.component->Render();
                return true;
            });
            if (rendered) return rendered;
            return ftxui::text(" the prompt editor failed to render (see the log)") | ftxui::dim;
        }
        // Never a null Element: the frame always reserves the editor's row
        // (kCriticalHeight). A failed build says so instead of a blank row
        // that silently takes no input.
        if (tabs_.Failed(tab)) {
            return ftxui::text(" the prompt editor failed to start (see the log)") | ftxui::dim;
        }
        return ftxui::emptyElement();
    }

    bool OnEvent(ftxui::Event event) override {
        // Resolved LIVE: a key arriving in the same frame as a tab switch
        // lands in the tab focused at event time -- the same rule the submit
        // paths follow via focused_or_new_tab. Unhandled events return false
        // and keep propagating up (to with_keys' HandleGlobalKey and the
        // outer containers), the same posture as any leaf component. The
        // whole entry is held, not just the component: a submit that closes
        // this tab (/detach-session) runs inside the call, and the editor's
        // handler goes on writing the state the editor owns after it.
        const auto live = tabs_.Live(focused_tab_());
        return live.component != nullptr &&
               GuardEditor("OnEvent", [&] { return live.component->OnEvent(std::move(event)); });
    }

    // The ModalHost contract: being the focused tab's editor IS being the
    // active thing. Both defer to the live slot, so Focused()'s walk from
    // the root (through the modal stack, with_keys, session_view) terminates
    // in the Input that should hold the keyboard.
    bool Focusable() const override { return tabs_.Built(focused_tab_()); }

    ftxui::Component ActiveChild() override { return resolve(); }

    PerTabPromptEditors& tabs_;
    std::function<std::string()> focused_tab_;
};

ftxui::Component MakePerTabPromptEditor(PerTabPromptEditors& tabs,
                                        std::function<std::string()> focused_tab) {
    return ftxui::Make<PerTabEditorHost>(tabs, std::move(focused_tab));
}

// --- MentionQuerySlots -------------------------------------------------------

MentionQuerySlots::Polled MentionQuerySlots::Poll(const std::string& tab, const std::string& scope,
                                                 const std::string& prefix, Clock::time_point now) {
    std::lock_guard lock(mtx_);
    Slot& slot = slots_[tab];
    if (slot.query != 0 && slot.scope == scope && slot.prefix == prefix) {
        if (slot.ready) {
            // Consume: this answer belongs to exactly the query the caller
            // just asked about, and the MentionSuggestor contract is
            // deliver-once (the render gate stops polling after a present
            // result).
            slot.ready = false;
            slot.in_flight = false;
            return {Polled::Kind::kAnswer, std::move(slot.result)};
        }
        // Still waiting -- unless the job was evicted unrun (the queue drops
        // the oldest droppable job when full), which nothing reports: past
        // the bound the query is asked again.
        if (slot.in_flight && now - slot.armed_at < kMentionQueryRetryAfter) return {};
        if (slot.in_flight) {
            // Asked again as the same query: either job's answer lands.
            slot.armed_at = now;
            return {Polled::Kind::kSubmit, {}, slot.query};
        }
    }
    // A new (tab, prefix) pair: arm it. Whatever was in flight for this tab
    // under a different prefix is superseded -- its completion, if it arrives
    // late, fails Complete's prefix guard below and is dropped rather than
    // clobbering the newer query. An answer that landed but was never
    // consumed (the caller re-armed before the next frame) is discarded the
    // same way: ready/result are overwritten here.
    slot.scope = scope;
    slot.prefix = prefix;
    slot.query = ++next_query_;
    slot.in_flight = true;
    slot.armed_at = now;
    slot.ready = false;
    slot.result.clear();
    return {Polled::Kind::kSubmit, {}, slot.query};
}

void MentionQuerySlots::Complete(const std::string& tab, std::uint64_t query,
                                 std::vector<std::string> paths) {
    std::lock_guard lock(mtx_);
    const auto it = slots_.find(tab);
    // No slot: the query died with the tab (ForgetTab) -- nothing to deliver.
    // Another query: the worker's answer is for one the user has already
    // moved past (another prefix or scope, or a slot forgotten and armed
    // again) -- the staleness drop the shared-slot design could not make
    // per-tab, which is what let one tab's answer poison another's.
    // Not in flight: the answer was already consumed (a retried query's
    // second answer, or a duplicate); setting `ready` again would hand the
    // editor an answer it already used.
    if (it == slots_.end() || it->second.query != query || !it->second.in_flight) return;
    it->second.result = std::move(paths);
    it->second.ready = true;
    it->second.in_flight = false;
}

void MentionQuerySlots::Forget(const std::string& tab) {
    std::lock_guard lock(mtx_);
    slots_.erase(tab);
}

// --- MakeMentionSuggestor ----------------------------------------------------

MentionSuggestor MakeMentionSuggestor(
    AppState* app, MentionQuerySlots& slots,
    std::function<std::string(const std::string& session_id)> session_root_fallback) {
    // `session_root_fallback` maps a session id to the project root a
    // SESSIONLESS-flavored query would use. Production passes the empty
    // function (sessioned tabs query BY SESSION -- the server resolves the
    // root); tests pass a table so no RPC worker is needed. Kept a parameter
    // rather than a AppState method probe because the fallback's correct
    // answer differs per caller and the seam documents that in one place.
    return [app, &slots, session_root_fallback = std::move(session_root_fallback)](
               const std::string& prefix) -> std::optional<std::vector<std::string>> {
        if (app == nullptr) return std::vector<std::string>{};
        const std::string tab = app->FocusedTabId();
        const std::string sid = app->FocusedSessionId();
        // What the query is asked in: an answer from another scope is not
        // this one's (MentionQuerySlots::Complete).
        const std::string scope = sid.empty() ? std::string("project") : "session:" + sid;

        // Per-tab slot, keyed by the tab id the scope used to embed. The
        // slot handoff comes FIRST: arming is what makes a later Complete()
        // deliverable, so it must happen before the RPC can answer, whatever
        // the submission path below does. Only an armed slot submits.
        auto polled = slots.Poll(tab, scope, prefix);
        const std::uint64_t query = polled.query;
        if (polled.kind == MentionQuerySlots::Polled::Kind::kAnswer) return std::move(polled.answer);
        if (polled.kind == MentionQuerySlots::Polled::Kind::kWaiting) return std::nullopt;

        // Submission. Empty prefix INCLUDED: a bare `@` is a live query whose
        // empty prefix asks the server for the project-root listing (the
        // resolver answers "" with the root's entries, directories
        // '/'-suffixed -- bash-completion shape). The old client-side
        // `if (prefix.empty()) return {}` short-circuit made a bare `@` a
        // permanent no-op -- the list could never open. The server scopes
        // every request (session id or project root, validated & clamped
        // server-side), so nothing here is unscoped even for "".
        if (!sid.empty()) {
            app->RequestSuggestPaths(sid, prefix, kMentionSuggestionCount,
                                     [&slots, tab, query](std::vector<std::string> paths) {
                                         slots.Complete(tab, query, std::move(paths));
                                     });
        } else {
            // Sessionless tab: scope to the project root the tab's first
            // message would create the session with. Production passes
            // CurrentProjectRootOrEmpty(); a test's fallback answers from
            // its table.
            const std::string root =
                session_root_fallback ? session_root_fallback(sid) : std::string();
            if (root.empty()) {
                // No project context at all (a stray cwd failure): nothing
                // can be asked, so the answer is empty, NOW. "Still in
                // flight" (nullopt) was forever: the editor kept its query
                // pending and the redraw pump posted a frame every tick for
                // as long as the caret sat in the @-token. The slot armed
                // above asked nothing, so it is dropped with the answer.
                slots.Forget(tab);
                return std::vector<std::string>{};
            }
            app->RequestSuggestPathsForRoot(root, prefix, kMentionSuggestionCount,
                                            [&slots, tab, query](std::vector<std::string> paths) {
                                                slots.Complete(tab, query, std::move(paths));
                                            });
        }
        return std::nullopt;
    };
}

}  // namespace minimal::client
