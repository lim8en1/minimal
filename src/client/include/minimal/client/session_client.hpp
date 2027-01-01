#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_set>
#include <vector>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "minimal/common/logger.hpp"

#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/support/status.h>
#include <grpcpp/support/sync_stream.h>

#include "minimal/client/sdk/subscribe_outcome.hpp"
#include "minimal/v1/session_service.pb.h"
#include "minimal/client/rpc_policy.hpp"
#include "minimal/client/sdk/policy.hpp"

namespace minimal::client {

// The explicit EndSession.Mode a stream ends with. The proto REQUIRES one
// (MODE_UNSPECIFIED is refused server-side); DETACH lets the session keep
// running (close/detach flow, quit teardown), TERMINATE kills the session
// and everything in flight (the close confirmation's "close anyway").
enum class EndSessionMode { kDetach, kTerminate };

// How a stream attaches to a live session (Attach.mode). A driver takes part
// (turns, commands, prompt answers) and holds the session open; an observer
// only watches -- it never stands in the way of a resume, and its writes are
// refused. A Stream that observes becomes a driver on its first write.
enum class AttachMode { kDriver, kObserver };

// Transport layer for the TUI: owns one gRPC channel and spawns persistent per-tab
// streams. The headless client (`minimal run`) still uses RunTurn() directly below; the two
// share a channel but are independent RPC lifecycles.
class SessionClient {
    // The generated stub, defined in session_client.cpp. It is a nested class
    // (v1::SessionService::Stub), which cannot be forward-declared, and naming
    // it here put session_service.grpc.pb.h in every TU that includes this one.
    struct ServiceStub;

public:
    using ServerEvent = v1::ServerEvent;
    using EventCallback = std::function<void(const ServerEvent&)>;

    // Options for creating a new session/stream (also drives CreateSession). Declared here,
    // above the nested Stream class, so Open()/Attach() can reference it by name.
    struct CreateOptions {
        std::string project_root;
        std::string agent_preset;
        // "<provider>/<model>", empty = the preset's own. Outranks it.
        std::string model;
        std::string name;
        // UNSPECIFIED lets settings.json permissions.default_run_mode decide. The
        // headless client asks for
        // ALLOW_ONLY explicitly, because it has no human to answer a prompt.
        v1::PermissionRunMode run_mode = v1::PERMISSION_RUN_MODE_UNSPECIFIED;
        // Non-empty means RESUME this stored session instead of creating a new
        // one. The stored row's name/project_root govern, so those are not
        // sent with it; agent_preset (like model) is, and replaces the stored
        // preset when set.
        std::string resume_session_id;
        // Signal subscriptions ("ci/build.completed", "sessions", ...). Sent
        // either way -- like run_mode, a property of this invocation, never of
        // the stored row. Validated server-side; an unknown selector fails the
        // create.
        std::vector<std::string> signals;
        // Ceiling on tool rounds per turn (0 = the preset's `steps`). Like
        // signals, a property of this invocation.
        int max_steps = 0;
        // Per-run plugin options: plugin name -> JSON object text.
        std::map<std::string, std::string> plugin_options;
        // agent_preset/model came from the project's remembered last pick,
        // not a choice made now: the server falls back instead of refusing
        // when they no longer resolve (see created() for what actually ran).
        bool remembered_selection = false;
        // Session management (CreateSessionRequest). origin picks the
        // retention default: the headless client says HEADLESS.
        v1::SessionOrigin origin = v1::SESSION_ORIGIN_UNSPECIFIED;
        // Not sent on a resume, like name/project_root: the stored row's
        // launcher and retention class govern.
        std::string launched_by_session_id;
        std::string retention_class;
        // A group reference ("new:<name>", "<name>", "<name>@<path>", ULID).
        // Sent on a resume too: there it must name the session's own group.
        std::string group;
    };

    // One persistent session stream: a single gRPC bidi with its own reader thread
    // (delivers ServerEvents to the callback) and writer thread (queues ClientEvents).
    // One Stream per UI tab. Shares this SessionClient's channel.
    class Stream {
    public:
        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;
        ~Stream();

        // Creates a fresh session -- or, when opts.resume_session_id is set,
        // RESUMES that stored session (CreateSession carries the id; the
        // stored row's name/project_root govern, so those are not sent) --
        // and names the bidi with a ClientEvent
        // carrying the id and an empty Attach{} payload (the documented
        // no-work naming mechanism; a payload-less event draws the server's
        // "no payload" warning), so the stream is attached even before the
        // caller's first real turn. Does NOT start reader/writer threads
        // yet. Returns the session_id, or nullopt on failure (see status()).
        std::optional<std::string> Open(const CreateOptions& opts);
        // The row a successful Open() created or resumed (what actually ran:
        // agent_preset, and model -- empty when it runs the default).
        const v1::SessionSummary& created() const { return created_; }

        // Attaches to a session ALREADY LIVE server-side by id (a subagent the
        // parent's stream just announced). Names the stream on its first
        // ClientEvent; does not start threads yet. Never fails here -- and
        // never performs a RESUME: a stored (not live) session must go through
        // Open() with resume_session_id, because OpenSession resolves its id
        // against the live registry only and would answer NOT_FOUND. The
        // returned optional is always engaged; a failed attach surfaces
        // later, as the reader's Finish() status via the on-closed callback.
        // `mode` kObserver: the stream watches (a session someone else is
        // driving) until its first write -- a message, a command, a prompt
        // answer, a cancel, a terminate -- which goes out behind an
        // Attach{DRIVER} that promotes it in place. A detach is no write.
        std::optional<std::string> Attach(const std::string& session_id,
                                          AttachMode mode = AttachMode::kDriver);
        // Still watching: no write has promoted it (see Attach).
        bool observing() const { return observing_.load(std::memory_order_acquire); }
        // Promotes a watching stream now, ahead of any write: queues the
        // Attach{DRIVER} a first write would. A reconnect attaches as an
        // observer for the resync snapshot it is owed, then drives as the
        // stream it replaces did. No-op when not watching.
        void Promote();

        // Starts the reader + writer threads. Call AFTER the owning tab is registered in
        // AppState so a dispatched event can never find an unregistered entry, and after
        // Open() or Attach() named the stream (an unnamed one has no call: Send() is
        // queued for nothing). Idempotent. Throws std::system_error when a thread cannot
        // be started; the stream is then closed (Send() refuses) and stays so.
        void Resume();

        // Fires at most once, from the reader thread, when the reader ends --
        // whatever ended the call: the server closing it (the session
        // terminated), this client's Close() (CANCELLED) or Detach(), a
        // transport failure, or an attach the server refused -- as opposed to a
        // normal turn completing, which the stream stays open across. Never for
        // a stream whose Resume() did not start a reader (it was closed first),
        // nor for one whose Resume() threw (the caller has that failure).
        // Set BEFORE Resume(), same two-phase discipline as the event callback:
        // the owning tab must be registered first so this can never be
        // dispatched to something that doesn't exist.
        //
        // The reader's Finish() status is handed TO the callback, borrowed for
        // the call (copy it to keep it). It must not block: Detach's bounded reader wait covers the reader's Read(), not
        // this callback, so a blocking one holds Detach (and quit) with it.
        // It must not take an owning copy of this Stream (a GetStream copy made
        // here can be the last owner while ~Stream is running, and the reader
        // would then join itself -- std::terminate) nor call its lifecycle or
        // writing members (Close, Detach, Send, Resume). Reading its atomics --
        // received_any(), observing() -- is fine: that is what they are for.
        void SetOnClosed(std::function<void(const grpc::Status&)> cb);

        // Thread-safe enqueue of any ClientEvent (turn input, command invocation,
        // permission/confirmation answer, cancel). Non-blocking: queued and drained by the
        // writer thread. Returns FALSE when the event was dropped: the stream is
        // closing/closed, or the bounded send queue is full (the server stopped
        // reading) -- the caller should surface that rather than retry blindly.
        bool Send(const v1::ClientEvent& event);

    // Cancel the call, join the reader and writer, then Finish(). Safe from
    // any thread and idempotent (launch_state_'s kClosed latch), but not a
    // synchronization point: whichever of Close()/Detach() runs first tears
    // down, and a second call returns at once, before that teardown is done
    // (callers hold the Stream by shared_ptr). A bare close is read by the
    // server as a DETACH: the session keeps running (EndSession{TERMINATE}
    // ends it).
    //
    // The bidi context is CANCELLED before the joins: a writer blocked in
    // Write() (server stopped reading) or a reader blocked in Read() (wedged
    // connection) would otherwise hang Close() -- which runs on AppState's
    // stream closer (CloseTab) or at quit -- forever. Cancel costs queued-but-unsent
    // events, which is consistent with Close's documented destructiveness:
    // the session is being torn down regardless.
    //
    // SELF-JOIN INVARIANT: ~Stream runs Close(), and ~Stream can itself run
    // ON the reader thread (the on_closed_ callback dropping the last
    // Stream reference). Close() detects that case and detaches the reader
    // instead of joining it -- joining the current thread throws, and an
    // unjoined joinable std::thread destroyed in ~Stream terminates. This
    // is safe only because the reader lambda's tail after on_closed_ is
    // empty: the thread never touches members again.
    void Close();

    // S5.4: the graceful sibling of Close(). Sends EndSession{mode} --
    // DETACH (the default: quit teardown, tab close, /detach-session; the
    // session keeps running) or TERMINATE (the close confirmation's
    // "close anyway": the session and everything in flight are destroyed)
    // -- queued ahead of closing_, so anything already pending flushes
    // first, then half-closes and joins WITHOUT the TryCancel() Close()
    // uses -- the point of an explicit EndSession is to let the writer
    // actually deliver that message rather than possibly losing it to a
    // cancel race, and the server ends this stream's RPC normally once it
    // reads the mode (Dispatch's read loop, session_service.cpp), so there
    // is nothing here for a cancel to rescue -- NORMALLY. The writer's join
    // is still bounded (2 s): a server that wedged mid-turn leaves the
    // writer blocked in a flow-control-stalled Write(), and a plain join
    // would hang the whole client at quit. Past the bound the context IS
    // cancelled: the client is quitting or destroying the tab (Detach runs
    // only from DetachAllTabs at teardown and the close-confirmation
    // paths), so losing the unsent tail and ending the RPC with a
    // CANCELLED status is acceptable there. With DETACH the SESSION keeps
    // running; only this stream ends. With TERMINATE, a stream that did not
    // finish OK (cancelled past the bound, transport failure) may have lost
    // the EndSession, which the server would read as a detach: the
    // terminate is resent on a fresh, bounded call (TerminateOnFreshCall),
    // so the user's "close anyway" is never silently downgraded: any
    // TERMINATE whose EndSession is not proven delivered -- not written, not
    // finished OK, or riding a watcher promotion the server may refuse -- is
    // resent. Safe from any thread, idempotent
    // (shares Close()'s launch_state_ kClosed latch -- whichever of the two
    // runs first wins; a second call returns before the first is done). A stream whose Resume() never ran before this fires
    // is reaped directly (cancel + Finish()), not via the graceful path
    // below -- see the definition.
    void Detach(EndSessionMode mode = EndSessionMode::kDetach);

        // Unblocks the underlying call without the full Close() discipline
        // (joins, Finish). For streams being discarded without ever having
        // been resumed -- a duplicate AttachTab that must not terminate the
        // session the way closing its second bidi would.
        void Cancel();

        // Thread-safe snapshot of the RPC outcome: Finish()'s status after
        // Close(), or the reader's error when the server died mid-stream.
        grpc::Status status() const;
        const std::string& session_id() const { return session_id_; }
        bool resumed() const {
            std::lock_guard<std::mutex> lk(launch_mtx_);
            return ever_resumed_;
        }

        // True once the reader delivered at least one ServerEvent. The
        // on-closed handler's one reliable attach-refusal discriminator: a
        // stream the server refused (unknown/terminated session at OpenSession)
        // ends WITHOUT ever having delivered an event, while a stream that was
        // genuinely attached and later terminated ends with the same NOT_FOUND
        // status after a lifetime of events. Status code alone cannot tell
        // these apart; this can.
        bool received_any() const { return received_any_.load(std::memory_order_acquire); }

    private:
        friend class SessionClient;
        Stream(std::shared_ptr<grpc::Channel> ch, EventCallback cb);

    void LaunchReaderThread();
    void LaunchWriterThread();
    void OpenBidi();             // constructs the gRPC bidi once (lazy); threads start in Resume()
    // Queues the naming ClientEvent (session_id + Attach{}, with the mode for
    // an observer).
    void EnqueueNamingEvent(AttachMode mode = AttachMode::kDriver);
    // Joins the reader thread, EXCEPT on the reader thread itself (see
    // Close()'s self-join invariant): there it detaches instead -- joining
    // the current thread throws and would std::terminate via ~Stream.
    void JoinReaderOrDetachSelf();
    // Waits (bounded by kDetachJoinTimeout) for `exited_flag` to latch under
    // qmtx_; past the bound, cancels the call and waits again, unbounded --
    // the cancel guarantees the blocked Write()/Read() unblocks promptly.
    // Shared by Detach()'s writer_/reader_ joins (identical logic, different
    // thread/cv/flag). False when it had to cancel.
    bool WaitForExit(std::condition_variable& cv, bool& exited_flag);
    // Detach(kTerminate)'s fallback when the stream did not end cleanly: a
    // bounded one-message OpenSession whose first event is EndSession{TERMINATE}.
    void TerminateOnFreshCall();

        std::shared_ptr<grpc::Channel> channel_;
        std::unique_ptr<ServiceStub> stub_;

        EventCallback event_cb_;
        std::function<void(const grpc::Status&)> on_closed_;
        std::string session_id_;
        v1::SessionSummary created_;

        // Must outlive the bidi below -- gRPC requires the ClientContext used to
        // create a call to stay alive for the call's whole lifetime, not just the
        // OpenBidi() call that creates it.
        grpc::ClientContext context_;

        // gRPC bidi for this session. The concrete writer type is grpc::ClientReaderWriter,
        // NOT a Stub nested type — OpenSession() returns exactly this.
        std::unique_ptr<grpc::ClientReaderWriter<v1::ClientEvent, v1::ServerEvent>> bidi_;
        std::mutex qmtx_;
        std::condition_variable send_cv_;
        std::deque<v1::ClientEvent> send_queue_;
        std::atomic<bool> closing_{false};
        // An observer's stream before its first write (Attach); flipped under
        // qmtx_ together with queuing the promotion.
        std::atomic<bool> observing_{false};
        std::atomic<bool> received_any_{false};   // reader: first event delivered (see received_any())

        // Bounded (kStreamSendQueueCap) like the server's outbound queue: a
        // stream whose server side stopped reading must not grow client memory
        // without limit.

        // Guards status_: written by Open/Attach (constructor thread), the
        // reader thread (its own Finish), and Close(); read via status() from
        // any thread.
        mutable std::mutex status_mtx_;
        grpc::Status status_;
        void SetStatus(const grpc::Status& status);

        std::thread writer_;
        std::thread reader_;
        // Bounded-join support for Detach(): a plain join() has no timeout,
        // and a writer blocked in a flow-control-stalled Write() (wedged
        // server) would hang quit forever. The writer latches writer_exited_
        // under qmtx_ just before returning; Detach waits with a timeout on
        // writer_cv_, cancels past the bound, waits again.
        std::condition_variable writer_cv_;
        bool writer_exited_ = false;   // guarded by qmtx_; set once, near the writer's end
        // Same bounded-join support, mirrored for the reader: the writer's
        // bound alone isn't enough, because WritesDone() needs no reply and
        // so finishes quickly whether or not the SERVER is still alive --
        // Detach() then fell to a plain, unbounded reader join, and a server
        // that stopped responding but never closed the socket hung quit
        // forever. Latched under qmtx_ at the same point closing_ already
        // is (right after the reader's own Finish(), before on_closed_).
        std::condition_variable reader_cv_;
        bool reader_exited_ = false;   // guarded by qmtx_; set once, near the reader's end
        // Resume() failed to launch the writer and threw: the caller owns that
        // failure, so the reader's end fires no on_closed_ -- its CANCELLED
        // would read as the session ending. Guarded by qmtx_.
        bool launch_abandoned_ = false;
        // Whether the writer's Write() of an EndSession returned true. A
        // clean finish is not proof on its own: a write error before the
        // EndSession breaks the writer, which still half-closes cleanly, and
        // the server finishes OK having read a bare drop (DETACH).
        bool end_session_written_ = false;   // guarded by qmtx_

        // Single source of truth for the resume/close race. Resume() (does it
        // get to launch threads?) and Close()/Detach() (were there ever any
        // threads to join?) used to answer from two independent atomics
        // (resumed_, closed_) with no shared critical section -- a Detach()
        // landing between the owning AppState registering this stream's tab
        // and its own Resume() call could latch "closed" while Resume() had
        // already read "not resumed" and was about to launch reader_/writer_
        // anyway (a joinable thread pair destroyed moments later in ~Stream
        // -> std::terminate); or Detach() could find no writer thread to
        // bound its wait against and, since its graceful path deliberately
        // skips an up-front cancel, never issue one at all -- Finish() then
        // blocks forever waiting for a naming event that was queued but
        // never sent (a hang at quit). One mutex-guarded transition makes
        // "may I start" and "how do I tear down" the same decision: Resume()
        // launches the threads from INSIDE the critical section (the thread
        // constructors return immediately, so this cannot deadlock), and
        // Close()/Detach() read whether that already happened before
        // deciding how to reap the call.
        enum class LaunchState { kIdle, kRunning, kClosed };
        mutable std::mutex launch_mtx_;
        LaunchState launch_state_ = LaunchState::kIdle;
        bool ever_resumed_ = false;   // guarded by launch_mtx_; latched once Resume() actually ran
    };

    explicit SessionClient(std::string server_address);
    ~SessionClient();

    // Cancels every live PluginSubscribe and Watch call (the destructor's
    // sweep, callable early), and latches later ones off: they are not made
    // (kCancelled). The TUI calls this BEFORE its plugin environment is
    // destroyed: plugin destructors run at env teardown and a subscribing
    // plugin that joins its worker there would otherwise deadlock -- the
    // worker parked in Read() on a stream nobody has cancelled yet, while
    // ~SessionClient's own sweep only fires later (after env is already
    // gone). Idempotent; safe from any thread.
    void CancelSubscriptions();
    // Whether CancelSubscriptions ran: a subscription ending CANCELLED after
    // it is this client's own doing, not the server's.
    bool SubscriptionsCancelled() const;

    SessionClient(const SessionClient&) = delete;
    SessionClient& operator=(const SessionClient&) = delete;

    // Waits up to `timeout` for the shared channel to be usable. Reported rather than
    // thrown: "no server running" is ordinary for a client expected to spawn one.
    bool WaitForConnected(std::chrono::milliseconds timeout);

    // Creates a new persistent Stream sharing this channel. The callback is the one place
    // every tab's reader funnels events: AppState.DispatchToSlot keys off each event's own
    // session_id, so all streams can share a single dispatcher. It runs on the stream's
    // reader thread, so it must not Close()/Detach() that stream or drop its last
    // reference: the reader reads on after it returns (a throw is contained and logged).
    // A made stream is unnamed: Open() or Attach() it, once, before Send()/Resume().
    std::shared_ptr<Stream> MakeStream(EventCallback cb);

    // --- Headless single-turn plumbing (kept intact; see app.cpp) ---

    // Returns the new session id, or a failure status.
    struct CreateResult {
        std::string session_id;
        grpc::Status status;
        v1::SessionSummary summary;  // the row as created (group, retention, ...)
    };
    CreateResult CreateSession(const CreateOptions& options);

    // Client presence (PresenceRequest in the proto): opens the call that
    // holds the server for as long as this client lives, and waits up to
    // `timeout` for the server to confirm it. OK once held; otherwise the
    // server's answer -- UNAVAILABLE with the draining detail from a server
    // on its way out (client::IsServerDraining), UNIMPLEMENTED from a build
    // without the call -- or DEADLINE_EXCEEDED. The hold ends with this
    // object. A call that did not hold is ended before this returns, so a
    // later attempt starts afresh; once held, a second call is refused --
    // unless the held call has ended (its server went): the new call then
    // replaces it, so a client that reconnects holds the next server.
    // Thread-safe: concurrent calls are answered one after another.
    grpc::Status HoldServer(std::chrono::milliseconds timeout);

    // After the server went (a tab's stream died on the transport): makes the
    // channel try the target again at once -- past the backoff its failed
    // connects built up, which could hold a server that is back for seconds
    // -- waits up to `timeout` for it to connect, and holds the server again
    // (HoldServer) when the last hold ended: a hold not ended yet is given
    // kReconnectHoldEndWait to end with the connection it rode before it is
    // taken for live (only a stream went). OK once connected and held, or
    // the hold is the live one. The caller has made sure a server is
    // there to reach (EnsureServerRunning).
    grpc::Status Reconnect(std::chrono::milliseconds timeout);

    // Hears every PresenceEvent of the held server -- the confirming one and
    // each change after it (the model-metadata fetches running, the model
    // catalog's generation) -- on the presence reader's thread; and, when one
    // has arrived already, the latest at once, on this thread. Called under
    // the feed's lock, so events arrive in order and none after a call that
    // replaced the listener returns: it must be quick, never block, and not
    // call back in here. One listener; an empty one removes it.
    using PresenceListener = std::function<void(const v1::PresenceEvent&)>;
    void SetPresenceListener(PresenceListener listener);

    // Scrollback, keyset-paginated -- a separate RPC from the live bidi stream so
    // paging through a 512k-1M token history never competes with turn traffic.
    // before_seq is the exclusive upper bound (nullopt = most recent page); see
    // GetMessagesRequest for why this is optional rather than a 0-means-newest
    // sentinel. Feeds directly into SessionState::ApplyScrollbackPage.
    struct GetMessagesResult {
        v1::GetMessagesResponse response;
        grpc::Status status;
    };
    GetMessagesResult GetMessages(const std::string& session_id,
                                  std::optional<int64_t> before_seq, int32_t limit);
    // Any page shape (after_seq delta pages included), with the same bounded
    // deadline -- what the TUI's scrollback fetch and the plugin seam use.
    GetMessagesResult GetMessagesPage(const v1::GetMessagesRequest& request);

    // The session picker's list. project_root empty requires include_all_dirs.
    struct ListSessionsOptions {
        std::string project_root;
        bool include_all_dirs = false;
        int32_t limit = kSessionListPageSize;
        // Keyset cursor (exclusive upper bound on updated_at, tie-broken by
        // id), mirroring ListSessionsRequest's before_updated_at/before_id --
        // both empty/nullopt means "first page". The picker's "load more"
        // (T8) is the first caller; before that, this was on the wire and
        // reachable from no client call site at all.
        std::optional<int64_t> before_updated_at;
        std::optional<std::string> before_id;
        // Session management filters (ListSessionsRequest 7..10).
        bool roots_only = false;
        std::string children_of;
        std::string group_id;
        bool include_pruned = false;
        // State, outcome and preset filters (ListSessionsRequest 11..13);
        // empty = any. OR within one, AND across them.
        std::vector<v1::SessionLiveState> live_states;
        std::vector<v1::SessionOutcome> outcomes;
        std::vector<std::string> agent_presets;
        // One unit, across projects: this session and every session under
        // it (ListSessionsRequest 14).
        std::string root_session_id;
    };
    struct ListSessionsResult {
        v1::ListSessionsResponse response;
        grpc::Status status;
    };
    ListSessionsResult ListSessions(const ListSessionsOptions& options);

    // The request id a TUI /-command invocation carries ("cmd-N"), echoed on
    // its CommandResult. ONE counter per client: two commands on two of its
    // streams must never echo-collide. (The headless runs name theirs with a
    // process-unique id, since two `minimal run`s share a session.)
    std::string NextCommandRequestId() {
        return "cmd-" + std::to_string(command_counter_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    // Every page of a listing, following the server's next_cursor until a
    // page comes back without one; a cursor that does not move ends the walk
    // with an error rather than looping. `options`' cursor fields are ignored (the
    // walk starts at the first page); `options.limit` is the page size (<= 0:
    // kSessionListPageSize).
    // `keep` filters rows as they arrive (null keeps all). On a failed page
    // the rows gathered so far come back with that page's status.
    // `max_rows` (0: none) ends the walk once that many rows are kept -- a
    // caller that holds what it lists in a bounded place pages no further
    // than it can hold (`truncated` then says more MAY match: the server had
    // rows past them, unfiltered).
    struct ListAllSessionsResult {
        std::vector<v1::SessionSummary> sessions;
        grpc::Status status;
        bool truncated = false;
    };
    ListAllSessionsResult ListAllSessions(
        ListSessionsOptions options,
        const std::function<bool(const v1::SessionSummary&)>& keep = nullptr,
        std::size_t max_rows = 0);

    // One stored row by id (the startup --resume probe). NOT_FOUND for an
    // unknown id.
    // is_live comes from the live registry, like ListSessions'.
    struct GetSessionResult {
        v1::SessionSummary summary;
        grpc::Status status;
    };
    GetSessionResult GetSession(const std::string& session_id);

    // A new top-level session forked from `source_session_id`'s current state
    // (ForkSessionRequest: the active transcript as it stands, source
    // untouched). A
    // non-empty instruction becomes the fork's first user turn. The returned
    // session is LIVE server-side -- attach it, don't resume it.
    struct ForkSessionResult {
        v1::SessionSummary summary;
        grpc::Status status;
    };
    ForkSessionResult ForkSession(const std::string& source_session_id,
                                  const std::string& instruction);

    // The answering server's build identity (see ServerInfo in the proto).
    // UNIMPLEMENTED means a server older than the RPC -- see CheckServerBuild.
    struct ServerInfoResult {
        v1::ServerInfo info;
        grpc::Status status;
    };
    ServerInfoResult GetServerInfo();

    // @-mention suggestions, resolved by the server's MentionResolver so the
    // strategy is pluggable server-side and every frontend inherits it. Paths
    // are relative to the session's project_root; directories carry a trailing
    // '/'. An unknown session is NOT_FOUND.
    struct SuggestPathsResult {
        v1::SuggestPathsResponse response;
        grpc::Status status;
    };
    SuggestPathsResult SuggestPaths(const std::string& session_id, const std::string& prefix,
                                    int32_t limit);

    // The same suggestions for a SESSIONLESS tab (no session row yet): the
    // request scopes itself to `project_root` directly, and the answer is
    // relative to that root. An unknown/non-directory root is NOT_FOUND.
    SuggestPathsResult SuggestPathsForRoot(const std::string& project_root,
                                           const std::string& prefix, int32_t limit);

    // The /-command catalog: the GLOBAL half (plugins load at startup and
    // config is read once, so it cannot change mid-connection) plus, when
    // `project_root` is given, that project's own commands-md discoveries
    // (ProjectCommandSource, resolved fresh per call server-side -- a project
    // command may shadow a global one of the same name). Feeds the prompt
    // editor's /-autocomplete and the /help overlay.
    struct ListCommandsResult {
        v1::ListCommandsResponse response;
        grpc::Status status;
    };
    // `session_id`, when set, scopes the project half to that session's own
    // root (server-resolved) instead of `project_root`.
    ListCommandsResult ListCommands(const std::string& project_root = {},
                                    const std::string& session_id = {});

    // Executes a SESSIONLESS /-command (a Sessionless<> command on the
    // server: /help, /sessions and their future siblings). Dispatched with
    // no session at all -- the wire path that lets a sessionless tab run a
    // command without minting a row. Bounded like ListCommands; a transport
    // failure arrives as an ERROR CommandResult (never a dropped answer).
    v1::CommandResult RunSessionlessCommand(const std::string& name,
                                            const std::vector<std::string>& positional,
                                            const std::string& raw);

    // The agent picker's list: every agents/*.md preset's name + description,
    // fetched fresh on each open (unlike ListCommands, config can gain a new
    // preset file between opens and there is no invalidation machinery to
    // notice that, so this simply asks every time -- the list is small).
    // `project_root` scopes the listing to the client's project (project-local
    // agents/ merged, project shadows global); empty means global only.
    struct ListAgentPresetsResult {
        v1::ListAgentPresetsResponse response;
        grpc::Status status;
    };
    ListAgentPresetsResult ListAgentPresets(const std::string& project_root = {});

    // The model picker's list: every configured or discovered model ref.
    // refresh_discovery re-fetches every discover-entry's catalog first
    // (provider catalogs are fetched in parallel server-side, but the wall
    // clock is still bounded by the slowest provider -- hence the longer
    // deadline than a pure listing gets). The bare listing never triggers a
    // fetch, so it keeps the short standard deadline.
    // refresh_discovery_in_background asks the server to refresh stale
    // listings without waiting for them (the TUI's start; never headless).
    struct ListModelsOptions {
        bool refresh_discovery = false;
        bool refresh_discovery_in_background = false;
    };
    struct ListModelsResult {
        v1::ListModelsResponse response;
        grpc::Status status;
    };
    ListModelsResult ListModels(const ListModelsOptions& options);

    // Deletes a stored session that has no stream open. The picker's delete
    // action closes the tab first; the server refuses an open session.
    grpc::Status DeleteSession(const std::string& session_id);
    // The same, saying what went: the session, its subagents and -- unless
    // keep_launched -- the runs it launched.
    struct DeleteSessionResult {
        v1::DeleteSessionResponse response;
        grpc::Status status;
    };
    DeleteSessionResult DeleteSessionSet(const std::string& session_id, bool keep_launched);

    // --- Session management: retention, the on-demand sweep, run groups ------
    template <typename Response>
    struct Answer {
        Response response;
        grpc::Status status;
    };
    Answer<v1::SessionSummary> UpdateSessionRetention(const std::string& session_id,
                                                      const std::string& retention_class);
    // One page of the prune (request.page_token: where it starts); the
    // response's next_page_token says whether to ask again.
    Answer<v1::PruneSessionsResponse> PruneSessions(const v1::PruneSessionsRequest& request);
    Answer<v1::ListRetentionClassesResponse> ListRetentionClasses();
    Answer<v1::CreateGroupResponse> CreateGroup(const v1::CreateGroupRequest& request);
    Answer<v1::GroupSummary> GetGroup(const std::string& ref, const std::string& project_root);
    // Every group, newest activity first: the server pages, this asks for
    // each page in turn and answers them as one response.
    Answer<v1::ListGroupsResponse> ListGroups(const std::string& project_root, bool all_dirs);
    Answer<v1::GroupSummary> UpdateGroup(const v1::UpdateGroupRequest& request);
    Answer<v1::DeleteGroupResponse> DeleteGroup(const std::string& ref,
                                                const std::string& project_root);

    // --- The generic plugin channel (E5; docs/EXTENSIBILITY.md 2.5) ----------
    //
    // A client plugin's OWN data path: the payloads are plugin-owned JSON that
    // core neither defines nor interprets. The plugin names its server-side
    // pair; the server dispatches through the ServiceRegistry.

    // One call, one JSON answer. status not-ok covers unknown plugin / refused
    // method / endpoint throw -- the message names which. `deadline` is the
    // UI's bound by default; a shell caller waiting on real work passes its own.
    struct PluginCallResult {
        std::string payload;   // the plugin's answer: JSON, or text a method offers
        grpc::Status status;
    };
    PluginCallResult PluginCall(const std::string& plugin_name, const std::string& method,
                                const std::string& json_payload,
                                std::chrono::milliseconds deadline = kPluginCallDeadline);

    // A plugin's push stream (PluginSubscribe in the proto). Blocks the
    // calling thread for the subscription's life -- call it from a worker,
    // never the UI thread -- handing each payload to `on_payload`. It ends
    // when `on_payload` returns false (kCancelled, `status` the cancelled
    // call's), the plugin ends it (kEnded), the call fails (kError, `status`
    // says why), or CancelSubscriptions runs (kError, CANCELLED; a call after
    // it is not made: kCancelled, `status` untouched). A throw from
    // `on_payload` ends the call and leaves.
    SubscribeOutcome PluginSubscribe(const std::string& plugin_name, const std::string& method,
                                     const std::string& json_payload,
                                     const std::function<bool(const std::string& json_payload)>& on_payload,
                                     grpc::Status* status = nullptr);

    // The status watch (WatchSessions in the proto): a unit's or a run
    // group's members' live status -- one snapshot first, then one status
    // per change, and a resync marker followed by a fresh snapshot when this
    // client read too slowly. Blocks the calling thread for the watch's
    // life, handing each message to `on_event`; it ends when `on_event`
    // returns false (kCancelled), the server ends it (kEnded), the call
    // fails -- a refused scope included (kError, `status` says why) -- or
    // CancelSubscriptions runs, which unblocks it like a plugin
    // subscription (kError, CANCELLED). After CancelSubscriptions a new
    // call is not made at all: kCancelled, `status` untouched.
    //
    // `canceller` (optional) ends this one watch from another thread -- a
    // unit's tab closed while its watch sat in a read with nothing to say.
    // Cancelled before the call starts, the call is not made (kCancelled).
    class CallCanceller {
    public:
        void Cancel();

    private:
        friend class SessionClient;
        // False when already cancelled: the call must not start.
        bool Register(grpc::ClientContext* context);
        // The call exists: a Cancel() that came before it lands now.
        void Started();
        void Unregister();
        std::mutex mtx_;
        grpc::ClientContext* context_ = nullptr;
        bool cancelled_ = false;
    };
    SubscribeOutcome Watch(const v1::WatchSessionsRequest& request,
                           const std::function<bool(const v1::SessionStatusEvent&)>& on_event,
                           grpc::Status* status = nullptr,
                           const std::shared_ptr<CallCanceller>& canceller = nullptr);

    // Opens the bidi stream, sends one user turn, and pumps ServerEvents to
    // `on_event` until the stream ends or `on_event` returns false. The
    // session is the run's own, but another client may join it (a `minimal
    // run --resume` while this run waits on its detached work): `on_event`
    // gets this run's events alone (OwnTurnScope's kOwner) -- its turn, the
    // wake turns its own work brings, and what happens outside any turn --
    // never another client's turn, nor the prompts that turn raises.
    //
    // The stream is READ TO END before finishing. gRPC's sync API blocks in
    // Write() when the peer is not reading, so finishing early with events still
    // in flight deadlocks both sides.
    //
    // `on_handle` is invoked ON RUNTURN'S THREAD, once, as soon as the handle
    // exists and BEFORE the first event is read. The handle's Cancel()
    // interrupts the session's running turn (an untargeted CancelTurn on this
    // stream: the session is the run's, so on one another client has joined
    // that may be the joiner's turn, and a turn of the run's still queued is
    // not withdrawn -- Terminate() ends them all);
    // Cancel is safe to call from another thread while RunTurn's thread reads,
    // and a no-op once the stream has closed. Publication is a callback rather
    // than an out-param because the reader is BY DESIGN another thread (SIGINT
    // watcher): a plain cross-thread read of a shared_ptr this thread wrote is
    // a data race, while a callback lets the caller store the handle behind a
    // release-store flag the cancel thread acquires.
    class TurnHandle;
    // `until_idle` false: the run ends with the turn's TurnCompletedEvent.
    // true: it ends only when `on_event` returns false, the session ends, or
    // TurnHandle::Terminate() is called -- for a caller that stays for the
    // turns the session runs on its own afterwards (a detached task's result
    // waking it); stopping at SessionIdleEvent is `on_event`'s to do.
    // Either way it also ends when the turn is refused or withdrawn (no
    // TurnCompletedEvent comes), and with DATA_LOSS when a gap in the stream
    // may hold the turn's end.
    grpc::Status RunTurn(const std::string& session_id, const std::string& text,
                         const std::function<bool(const ServerEvent&)>& on_event,
                         const std::function<void(const std::shared_ptr<TurnHandle>&)>&
                             on_handle = nullptr,
                         bool until_idle = false);

    struct CommandOptions {
        std::string name;  // without the leading '/'
        std::vector<std::string> positional;
        std::string raw;  // everything after the name, verbatim
        // Answers a ConfirmationRequest with one of its options; "" answers
        // nothing, which the command reads as no answer at all (not a decline:
        // that is the request's safe_option). Required, because a command that
        // asks and gets no answer blocks the server's worker until the stream
        // drops -- the headless client supplies one that declines with the safe
        // option, the same choice AllowOnly makes for permissions.
        std::function<std::string(const v1::ConfirmationRequest&)> on_confirm;
    };

    // Sends one CommandInvocation and pumps events until its CommandResult
    // arrives -- or, when that result says a turn was submitted (a prompt
    // command), until that turn's TurnCompletedEvent: the turn's events come
    // on this same stream, told from another client's by the command's
    // request id, which the turn's TurnQueuedEvent echoes (RunTurn's scope).
    // It also ends where RunTurn does, once the result said a turn was
    // submitted: that turn refused or withdrawn, the session ended, or --
    // at any point -- a gap in the stream that may hold the end (DATA_LOSS). Unlike RunTurn this may WRITE mid-stream: a confirming command
    // blocks server-side waiting for an answer that has to travel back up the
    // same stream.
    // `until_idle`: a submitted turn is followed past its TurnCompletedEvent
    // to the server's SessionIdleEvent -- for a prompt command whose turn
    // starts detached work. Unlike RunTurn's `until_idle`, which leaves the
    // stop at idle to `on_event`, this ends at SessionIdleEvent itself.
    // Either way `on_event` returning false, the session ending, or
    // TurnHandle::Terminate() ends it sooner (headless returns false at a
    // turn that started no detached work).
    // `on_handle`: as RunTurn's. Cancel interrupts the session's turn -- the
    // one the command submitted, once it runs -- and Terminate ends the
    // session, whichever phase the command is in.
    grpc::Status RunCommand(const std::string& session_id, const CommandOptions& options,
                            const std::function<bool(const v1::ServerEvent&)>& on_event,
                            const std::function<void(const std::shared_ptr<TurnHandle>&)>&
                                on_handle = nullptr,
                            bool until_idle = false);
    // Opens the stream and ATTACHES without submitting a turn -- what a client
    // owes an owned run announced by SessionLaunchedEvent. Attaching
    // lifts the initial-attach guard; the session is otherwise untouched, so
    // its events flow to `on_event` -- and its prompts are answered as
    // RunTurn answers them (a permission denied, a plugin prompt
    // UNAVAILABLE), since no one here can. Same read-to-end discipline as
    // RunTurn: returning false from `on_event` half-closes and drains.
    // Closing DETACHES -- the session and its turn keep running.
    grpc::Status Attach(const std::string& session_id,
                        const std::function<bool(const v1::ServerEvent&)>& on_event);

    // WATCHES a live session: an observer's stream (Attach{OBSERVER}) that
    // never writes, so it neither drives the session nor stands in the way of
    // a resume, and follows the session onto the instance a resume elsewhere
    // opens. Reads until `on_event` returns false or the session ends.
    // `on_handle`: Terminate() leaves -- an EndSession{DETACH}, never the
    // session's end; Cancel() does nothing (an observer cancels nothing).
    grpc::Status Observe(const std::string& session_id,
                         const std::function<bool(const v1::ServerEvent&)>& on_event,
                         const std::function<void(const std::shared_ptr<TurnHandle>&)>&
                             on_handle = nullptr);

    // One turn on a session ANOTHER client has open (a resume refused with
    // ALREADY_EXISTS): attaches as a driver, applies the switches, submits
    // the turn as one of its own (UserChatTurn.own_turn: queued behind a
    // running turn, never steered into it) and hands `on_event` the run's
    // events only (OwnTurnScope) -- not the other clients' turns, prompts
    // or errors. Prompts in the run's own turns get the RunTurn answers.
    struct LiveTurnOptions {
        std::string text;
        // Applied before the turn, at the turn boundary in stream order
        // (SetAgentPreset, then SetModel), each awaited: a refusal arrives as
        // its ERROR CommandResult, handed to `on_event`, and the turn is not
        // sent. Empty: no switch.
        std::string agent_preset;
        std::string model;
    };
    // Ends when `on_event` returns false, the run's turn is refused or
    // withdrawn, a switch is refused, or the session ends. `on_handle`:
    // Cancel() withdraws the run's queued turn (CancelQueuedTurn) or cancels
    // it once it runs -- never another client's -- and the run then ends
    // with that turn (a cancel before the turn went out sends none);
    // Terminate() DETACHES: the session is the other client's, and stays.
    // DATA_LOSS when a gap in the stream swallowed the end of the run's turn
    // (its outcome is in the transcript, not here).
    grpc::Status RunLiveTurn(const std::string& session_id, const LiveTurnOptions& options,
                             const std::function<bool(const v1::ServerEvent&)>& on_event,
                             const std::function<void(const std::shared_ptr<TurnHandle>&)>&
                                 on_handle = nullptr);

private:
    // Shared between RunTurn's thread (which reads) and a Cancel() caller
    // (which writes). One writer at a time is the gRPC sync-stream rule, so
    // every write on the stream -- RunTurn's permission answers included --
    // takes mu. stream is null before the turn is sent and after RunTurn
    // returns, which is what makes a late Cancel a harmless no-op.
    //
    // cancel_pending closes the publication race: the handle is published
    // (on_handle) BEFORE RunTurn stores `stream`, so a Cancel arriving in
    // that window used to find stream == nullptr and silently no-op -- the
    // interrupt was lost. It latches here instead, and RunTurn delivers the
    // cancel right after storing the stream, before its first Read().
    struct TurnControl {
        std::mutex mu;
        v1::ClientEvent cancel_event;
        v1::ClientEvent terminate_event;
        grpc::ClientReaderWriter<v1::ClientEvent, v1::ServerEvent>* stream = nullptr;
        bool cancel_pending = false;
        // Set once the write side is closed -- by RunTurn, or by a
        // Terminate() from another thread -- so it is closed exactly once.
        // Set under mu; atomic so the run's reader can peek at it per event
        // without queueing behind a Cancel()/Terminate() blocked in Write().
        std::atomic<bool> half_closed{false};
        bool terminate_pending = false;
        // A Cancel() was asked for (whatever it wrote). RunLiveTurn acts on it
        // as the run's turn moves: withdrawn once queued, cancelled once it
        // runs, never sent at all when it was asked for before.
        std::atomic<bool> cancel_requested{false};
        // What that Cancel() wrote (cancel_event's payload case, or 0 when it
        // only latched): RunLiveTurn sends what it did not.
        std::atomic<int> cancel_written{0};
    };

    // Builds the control a run's TurnHandle shares, hands the handle to
    // `on_handle`, then stores `stream` and delivers whatever the handle
    // latched in between. RunTurn and RunCommand both.
    // `detach_on_terminate`: Terminate() sends EndSession{DETACH} (a run on
    // a session it does not own), and Cancel() starts as a no-op until the
    // run sets cancel_event (under mu).
    std::shared_ptr<TurnControl> PublishTurnControl(
        const std::string& session_id,
        grpc::ClientReaderWriter<v1::ClientEvent, v1::ServerEvent>* stream,
        const std::function<void(const std::shared_ptr<TurnHandle>&)>& on_handle,
        bool detach_on_terminate = false);

public:
    // A run's interrupt, published by the call that made it -- what Cancel()
    // and Terminate() do depends on which:
    //   * RunTurn / RunCommand (a session of the run's own): Cancel() sends
    //     an untargeted CancelTurn -- the session's running turn ends with a
    //     TurnCompletedEvent carrying STOP_REASON_CANCELLED, and the run
    //     keeps reading until it arrives; Terminate() ends the SESSION
    //     (EndSession{TERMINATE}).
    //   * RunLiveTurn (another client's session): Cancel() withdraws the
    //     run's queued turn or cancels it by id once it runs, and cancels
    //     nothing when asked before the turn went out; Terminate() only
    //     DETACHES (EndSession{DETACH}) -- the session stays.
    //   * Observe: Cancel() cancels nothing (an observer has nothing to);
    //     Terminate() detaches.
    // A Cancel() that cancels nothing still writes: an Attach, which the
    // server reads on an attached stream as a no-op.
    // Either is safe to call before the run's stream exists (remembered, and
    // delivered the moment the run stores the stream) and a no-op once the
    // stream has closed. Both WRITE on the run's stream, and a gRPC sync
    // Write blocks while the server is not reading: against a wedged server
    // the caller blocks with it (headless restores the default signal
    // disposition first, so a second Ctrl-C still kills).
    class TurnHandle {
    private:
        // Pass-key: Token is private, so only SessionClient (a friend) can
        // name it -- the public constructor is uncallable from outside, which
        // is what std::make_shared's allocator context needs to see.
        struct Token {};

    public:
        void Cancel() {
            const auto control = control_;
            if (!control) return;
            control->cancel_requested.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(control->mu);
            // Already written (RunLiveTurn sent this very cancel as the run's
            // turn moved): never twice.
            if (control->cancel_written.load(std::memory_order_acquire) ==
                static_cast<int>(control->cancel_event.payload_case())) {
                return;
            }
            // Half-closed: the run is done sending (its turn ended, or
            // Terminate ran), and a Write after WritesDone is invalid.
            if (control->half_closed) return;
            if (control->stream != nullptr) {
                // A failed Write means the interrupt never left -- gRPC sync
                // Write returns false when the stream is dead/cancelled. The
                // reader's Finish will surface the transport death, but say
                // so here instead of dropping the press silently.
                if (!control->stream->Write(control->cancel_event)) {
                    common::DefaultLogger().warn("turn cancel could not be written "
                                                 "(stream already dead)");
                } else {
                    control->cancel_written.store(
                        static_cast<int>(control->cancel_event.payload_case()),
                        std::memory_order_release);
                }
            } else {
                // Published before RunTurn stored the stream (the on_handle
                // window): remember it -- RunTurn delivers the cancel right
                // after storing -- rather than silently dropping the
                // interrupt.
                control->cancel_pending = true;
            }
        }

        // Ends the run from another thread: its EndSession (TERMINATE for
        // RunTurn/RunCommand, DETACH for RunLiveTurn/Observe -- see the
        // class comment), then half-close. A bare half-close only detaches --
        // the session, and any detached work it runs, would go on unobserved.
        // On TERMINATE the server answers with SessionEndedEvent and the
        // run's read loop drains to the end. Same before-the-stream latching
        // as Cancel; a no-op once closed.
        void Terminate() {
            const auto control = control_;
            if (!control) return;
            std::lock_guard<std::mutex> lock(control->mu);
            if (control->half_closed) return;
            if (control->stream != nullptr) {
                // As Cancel: a failed Write never left, so say so.
                if (!control->stream->Write(control->terminate_event)) {
                    common::DefaultLogger().warn("session terminate could not be written "
                                                 "(stream already dead)");
                }
                control->stream->WritesDone();
                control->half_closed = true;
            } else {
                control->terminate_pending = true;
            }
        }

        explicit TurnHandle(std::shared_ptr<TurnControl> control, Token)
            : control_(std::move(control)) {}

    private:
        friend class SessionClient;
        std::shared_ptr<TurnControl> control_;
    };

private:
    std::string server_address_;
    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<ServiceStub> stub_;
    // The open presence call (HoldServer); null until one held. Set under
    // the mutex, which HoldServer holds throughout; replaced there once its
    // call ended, else destroyed only by ~SessionClient, which no other
    // thread can be inside.
    struct Presence;
    std::mutex presence_mutex_;
    std::unique_ptr<Presence> presence_;
    // The latest PresenceEvent and its listener (SetPresenceListener).
    // Shared with the presence reader, which may run past a hold's end.
    struct PresenceFeed;
    std::shared_ptr<PresenceFeed> presence_feed_;

    // Teardown registry for live PluginSubscribe calls. SHARED with each
    // subscriber (shared_ptr): ~SessionClient's cancel sweep and the
    // subscriber's own erase (PluginSubscribe's exit paths) both touch this
    // set, and a woken subscriber can run AFTER ~SessionClient's body --
    // with the set as a plain member its erase raced the member's own
    // destruction (use-after-destroy). The registry dies with the LAST
    // holder instead, so the erase is always on a live object.
    struct SubscribeRegistry {
        std::mutex mtx;
        std::unordered_set<grpc::ClientContext*> active;
        // Latched by CancelSubscriptions (guarded by mtx, same as active):
        // without this, CancelSubscriptions was a one-time SWEEP, not a
        // latch -- a plugin that re-subscribes AFTER it runs (its own
        // retry-on-error logic reacting to the kError/kCancelled the sweep
        // just produced) got a fresh, uncancelled context with no deadline.
        // Nothing would ever cancel it, and that plugin's own destructor
        // joining its subscriber thread hung quit -- the exact deadlock
        // CancelSubscriptions exists to prevent, reappearing one level down.
        bool shutting_down = false;
    };
    std::shared_ptr<SubscribeRegistry> subscribes_ = std::make_shared<SubscribeRegistry>();

    // One server-streaming call run to its end, the way PluginSubscribe and
    // Watch both need it: registered for CancelSubscriptions' sweep, on a
    // stub of its own (the call may outlive this object), and cancelled when
    // `on_message` returns false. `open(stub, context)` starts the call.
    template <typename Message, typename Open>
    SubscribeOutcome RunStream(Open open, const std::function<bool(const Message&)>& on_message,
                               grpc::Status* status, CallCanceller* canceller = nullptr);

    // Monotonic command request ids; the server echoes them verbatim.
    // ATOMIC, because its own comment describes the racy case as the reason it
    // exists: "two commands on different streams of the same client would
    // echo-collide". Two concurrent RunCommand calls on one SessionClient is
    // exactly that scenario, and a plain ++ from two threads is a data race that
    // can also produce the duplicate id this is meant to prevent. The class
    // header already advertises concurrent streams, and app.cpp already runs
    // Attach on other threads against the same object.
    std::atomic<std::uint64_t> command_counter_{0};
};

}  // namespace minimal::client
