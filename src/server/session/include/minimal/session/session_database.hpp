#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/message.hpp"
#include "minimal/session/pause_state.hpp"
#include "minimal/session/stored_message.hpp"
#include "minimal/session/policy.hpp"

struct sqlite3;      // opaque handle; <sqlite3.h> stays private to the .cpp
struct sqlite3_stmt;

namespace minimal::store {
class ExclusiveFileLock;  // the <db>.lock guard; held open for the process lifetime
}  // namespace minimal::store

namespace minimal::session {

// The two keyset-paging statements, exported VERBATIM. The EXPLAIN invariant
// tests assert the planner's plan for the statements that actually run --
// transcribing the SQL into a test produces a lookalike that drifts silently
// the moment the statement changes, which is how a reverted predicate passed
// its own guard.
inline constexpr std::string_view kMessagesPageSql =
    "SELECT seq, content_json, token_count, created_at, agent_preset, model, sent_by"
    " FROM messages"
    " WHERE session_id = ?1 AND discarded = 0 AND seq < COALESCE(?2, 9223372036854775807)"
    " ORDER BY seq DESC LIMIT ?3;";

// The delta-fetch twin of kMessagesPageSql: everything NEWER than the
// client's cursor, ascending. This is the "fetch only the changes" shape --
// an append-only transcript makes seq an exact content address, so a client
// holding rows through seq N needs only `seq > N`, never a re-send of the
// window it already has. has_more means MORE NEWER rows remain (the probe
// row), NOT "older pages exist" -- callers must not feed it to a
// load-older affordance.
inline constexpr std::string_view kMessagesPageAfterSql =
    "SELECT seq, content_json, token_count, created_at, agent_preset, model, sent_by"
    " FROM messages"
    " WHERE session_id = ?1 AND discarded = 0 AND seq > ?2"
    " ORDER BY seq ASC LIMIT ?3;";

// The session picker's page. The cursor is a PAIR because the sort key is:
// updated_at is not unique, and ordering is (updated_at DESC, id ASC). The
// SEEK is carried by the `updated_at <= COALESCE(?2, INT64_MAX)` ceiling --
// with no cursor it folds to `<= INT64_MAX`, with one it bounds the range --
// while the OR below only disambiguates the tie at the cursor, exactly like
// the old `(updated_at = ?2 AND s.id > ?3)` term. The previous
// `?2 IS NULL OR ...` prefix defeated the planner: every page request
// re-scanned the whole index from the top past every newer session, so paging
// the picker was O(n) per page and O(n^2) total. `?3 IS NOT NULL` preserves
// the old semantics of a cursor missing its id half (the tie tier is
// excluded), and `COALESCE(?3, '')` was rejected because it would silently
// include that tier instead.
//
// The v13 filters (?5..?8) are filters, never the seek: roots_only hides a
// launched run or group member that folds under its launcher or group IN ITS
// OWN PROJECT -- and only while that launcher or group is itself listed (a
// launcher that is a hidden run record, a deleted group: the run stays at the
// top level rather than vanish with it). One from another project stays
// listed, labelled; ?6 lists the runs a session launched (its child sessions
// among them); ?7 a group's members; ?8 admits run records (pruned rows).
// The two counts: every run the session launched, and those outside its
// unit (launched by its process, not started as its children) -- what a
// delete takes only when asked to.
inline constexpr std::string_view kSessionsPageSql =
    "SELECT s.id, s.root_session_id, s.name, s.name_source, s.project_root,"
    " s.agent_preset, s.created_at, s.updated_at, s.message_count,"
    " s.forked_from_session_id, s.model,"
    " s.launched_by_session_id, s.group_id, s.origin, s.retention_class,"
    " s.retention_source, s.pruned_at, s.last_stop_reason, s.last_failure, s.turn_count,"
    " g.name, g.project_root,"
    " (SELECT COUNT(*) FROM sessions c WHERE c.launched_by_session_id = s.id),"
    " (SELECT COUNT(*) FROM sessions c WHERE c.launched_by_session_id = s.id"
    "  AND c.root_session_id IS NULL),"
    " g.title, s.depth"
    " FROM sessions s LEFT JOIN groups g ON g.id = s.group_id"
    " WHERE (?1 IS NULL OR s.project_root = ?1)"
    " AND s.updated_at <= COALESCE(?2, 9223372036854775807)"
    " AND (s.updated_at < COALESCE(?2, 9223372036854775807)"
    "      OR (?3 IS NOT NULL AND s.updated_at = ?2 AND s.id > ?3))"
    " AND (?5 = 0 OR (?14 IS NOT NULL AND s.id IN (SELECT value FROM json_each(?14)))"
    "      OR ((s.launched_by_session_id IS NULL OR NOT EXISTS (SELECT 1 FROM sessions l"
    "           WHERE l.id = s.launched_by_session_id AND l.project_root = s.project_root"
    "           AND (?8 OR l.pruned_at IS NULL)))"
    "      AND (s.group_id IS NULL OR g.project_root != s.project_root"
    "           OR g.deleted_at IS NOT NULL)))"
    " AND (?6 IS NULL OR s.launched_by_session_id = ?6)"
    " AND (?7 IS NULL OR s.group_id = ?7)"
    " AND (?8 OR s.pruned_at IS NULL)"
    // ?9/?10 the id-set filter (JSON arrays; ListSessionsFilter::ids), ?11
    // the outcome bitmask (bit N = OutcomeClass ordinal N; 0 = any), ?12 the
    // preset list (a JSON array). ?9, ?10 and ?12 are no-ops when NULL; ?11
    // must be bound (NULL matches nothing), as ListSessions always does.
    " AND (?9 IS NULL OR s.id IN (SELECT value FROM json_each(?9))"
    "      OR (?10 IS NOT NULL AND s.id NOT IN (SELECT value FROM json_each(?10))))"
    " AND (?11 = 0"
    "      OR ((?11 & 1) AND s.last_failure = '' AND s.last_stop_reason = '')"
    "      OR ((?11 & 2) AND s.last_failure = '' AND s.last_stop_reason = 'end_turn')"
    "      OR ((?11 & 4) AND s.last_failure != '')"
    "      OR ((?11 & 8) AND s.last_failure = ''"
    "          AND s.last_stop_reason NOT IN ('', 'end_turn')))"
    " AND (?12 IS NULL OR s.agent_preset IN (SELECT value FROM json_each(?12)))"
    // ?14 (JSON array; ListSessionsFilter::fold_exempt) the rows roots_only
    // never folds: the live sessions, which a caller must still find.
    // ?13 one unit: its top and every row under it. A filter like ?6/?7,
    // not the seek: the page still walks the updated_at order.
    " AND (?13 IS NULL OR s.id = ?13 OR s.root_session_id = ?13)"
    " ORDER BY s.updated_at DESC, s.id ASC LIMIT ?4;";

// The startup orphan sweep's finds: session ids that rows of `messages` (or
// `compactions`) still name but `sessions` no longer holds. A loose index scan
// -- each step seeks the next DISTINCT session id through the table's
// (session_id, ...) index -- so the cost is one seek per session, never a
// probe per message: the sweep runs before listen on every start.
inline constexpr std::string_view kOrphanedMessageSessionsSql =
    "WITH RECURSIVE ids(sid) AS ("
    " SELECT (SELECT MIN(session_id) FROM messages)"
    " UNION ALL"
    " SELECT (SELECT MIN(session_id) FROM messages WHERE session_id > ids.sid)"
    " FROM ids WHERE ids.sid IS NOT NULL)"
    " SELECT sid FROM ids WHERE sid IS NOT NULL"
    " AND NOT EXISTS (SELECT 1 FROM sessions s WHERE s.id = ids.sid);";
inline constexpr std::string_view kOrphanedCompactionSessionsSql =
    "WITH RECURSIVE ids(sid) AS ("
    " SELECT (SELECT MIN(session_id) FROM compactions)"
    " UNION ALL"
    " SELECT (SELECT MIN(session_id) FROM compactions WHERE session_id > ids.sid)"
    " FROM ids WHERE ids.sid IS NOT NULL)"
    " SELECT sid FROM ids WHERE sid IS NOT NULL"
    " AND NOT EXISTS (SELECT 1 FROM sessions s WHERE s.id = ids.sid);";

// One schema change: the user_version it establishes plus the statements that
// establish it. Applied in order; all pending migrations run in a single
// transaction, so a failure leaves the database exactly as it was opened.
// `rewrite` reshapes stored rows a statement cannot (stored JSON): it runs
// after `statements`, inside the same transaction, and throws to abort it.
struct Migration {
    int version = 0;
    std::vector<std::string> statements;
    void (*rewrite)(sqlite3* db) = nullptr;
};

const std::vector<Migration>& DefaultMigrations();

// `minimal-server --check`'s look at the database: opened READ-ONLY, without
// the writer lock, migrations or the orphan sweep, so it answers beside a live
// server and changes nothing. `problem` is what a real open would refuse over
// that a read can see -- a symlink, not a database, a schema it cannot read, a
// schema version newer than this binary. (What only a writer meets, the lock
// a live server holds or a filesystem without WAL, is not probed.) `note`
// reports an older schema a real start migrates; nothing reads it as one. A
// missing file is neither: a real start creates it.
struct DatabaseProbe {
    std::optional<std::string> problem;
    std::optional<std::string> note;
};
DatabaseProbe ProbeSessionDatabase(const std::filesystem::path& db_path);

struct SessionSummary {
    std::string session_id;
    std::string name;
    // Where the name came from: 'explicit' (the user named it at creation),
    // 'default' (the free first-user-text rule), 'observer' (a plugin set it
    // later), or '' (pre-v6 rows). See IsExplicitlyNamed.
    std::string name_source;
    std::string project_root;
    std::string agent_preset;
    std::int64_t created_at_unix_ms = 0;
    std::int64_t updated_at_unix_ms = 0;  // last activity; the picker's sort key
    int message_count = 0;
    // Session FORK provenance (v7): the source session this one was forked
    // from, empty for everything else. A fork is a peer of its source, never
    // a run it launched.
    std::string forked_from_session_id = {};
    // The session's model override (v8), as a full "<provider>/<model>"
    // reference, empty (nullopt) when the user never named one -- a session
    // without an override runs whatever its preset resolves to, which is why
    // absence is stored as NULL rather than "". Written at creation
    // (--model) and by UpdateSessionModel (/model); read back on resume so
    // the choice survives a server restart.
    std::optional<std::string> model;

    // --- v13: links, retention, run record ------------------------------------
    // The session that launched this run: its process (a `minimal run` started
    // from its bash, its hook, ...) or its model, as a child session (v17).
    // A launched run is an ordinary session -- resumable, forkable -- that the
    // picker folds under its launcher. SET NULL when the launcher is deleted.
    std::optional<std::string> launched_by_session_id;
    // v17: the top of the unit a child session runs in, and how deep under it
    // (1 = the top's own child). A child joins its launcher's unit; anything
    // else -- a top-level session, a `minimal run`, a fork -- starts its
    // own: no root (nullopt) and depth 0. Fixed at creation, so a continued
    // or resumed child keeps its place.
    std::optional<std::string> root_session_id;
    int depth = 0;
    // The run group this session belongs to (GroupRecord), if any.
    std::optional<std::string> group_id;
    // The group's public name and home project, joined in for display (a
    // member listed outside its group's home carries a "part of" label).
    std::string group_name;
    std::string group_project_root;
    // The group's display title (v14), "" when it has none: lists show it in
    // place of the name.
    std::string group_title;
    // How it started: interactive | headless | fork | subagent (a child
    // session) ('' = pre-v13).
    std::string origin;
    // The retention CLASS name (settings sessions.retention_classes; "keep" is
    // built in). The duration is looked up at sweep time, so editing a class
    // re-tunes its sessions.
    std::optional<std::string> retention_class;
    // Why that class: flag | preset | group | default | user | inherited (a
    // child session, given its root's class at creation).
    std::string retention_source;
    // Set when the transcript was purged: the row is now a run record.
    std::optional<std::int64_t> pruned_at_unix_ms;
    // The last turn's outcome, written at every turn completion: what a run
    // record still says once its transcript is gone. result_json is read by
    // GetSession only (it can be kRunRecordResultCapBytes; a page of rows
    // carrying it would be large for nothing a list shows).
    std::string last_stop_reason;
    std::string last_failure;
    std::string last_result_json;
    // A child's system prefix prompt (v19, ChildSpec::system_prefix_prompt);
    // "" none. Read by GetSession only, like last_result_json.
    std::string system_prefix_prompt;
    // The pause its live session last stored (v20): what a reopen restores.
    // Read by GetSession only, like last_result_json.
    PauseState pause_state = PauseState::kNotPaused;
    int turn_count = 0;
    // Every run this session launched, and those outside its unit -- the
    // runs its process launched, which a delete takes beyond its child
    // sessions only when asked (a confirmation names them).
    int child_count = 0;
    int launched_count = 0;
};

// v13: what CreateSession records beyond the classic columns. Defaults are a
// row with no links and no class (a NULL class on a top-level row is kept
// forever, the safe reading).
struct SessionLinks {
    std::string origin;
    std::optional<std::string> retention_class;
    std::string retention_source;
    std::optional<std::string> launched_by_session_id;
    std::optional<std::string> group_id;
    // v17: a child session -- it joins its launcher's unit. CreateSession
    // then derives its root and depth from the launcher's row, and gives it
    // the root's retention class (source 'inherited') in place of
    // retention_class/retention_source. Requires launched_by_session_id.
    bool child = false;
    // v19: a child's system prefix prompt, kept for its resumes. "" none.
    std::string system_prefix_prompt;
};

// A run group: the sessions one tool invocation produced (a review's planner,
// nodes and merger). The ULID is the primary key, so links and renames stay
// stable; `name` is the public, user-typed identity, unique within the home
// project (`project_root`). Members may come from any project.
struct GroupRecord {
    std::string group_id;
    std::string name;
    std::string project_root;
    std::string tool;
    std::string idempotency_key;  // "" = none
    std::optional<std::string> launched_by_session_id;
    // running (until finished), ok | partial | failed (`group finish`), or
    // done (the sweeper closed an abandoned group: outcome unknown).
    std::string status;
    std::string output_path;
    std::optional<std::string> retention_class;
    // Set when the group was deleted: its members are gone, the row stays as
    // the record that the run happened.
    std::optional<std::int64_t> deleted_at_unix_ms;
    std::int64_t created_at_unix_ms = 0;
    std::int64_t updated_at_unix_ms = 0;
    // The display title (v14): what lists show in place of `name`, which stays
    // the identity people type. "" = none (lists show the name). Its source,
    // like a session's name_source: '' never titled, 'observer' generated
    // (SetGroupTitleIfUntitled), 'explicit' the user's (UpdateGroupTitle).
    std::string title;
    std::string title_source;
    // Plugin options every member's run inherits (v16): plugin name -> a JSON
    // object, as a run's --plugin-option. Stored, never interpreted: what a
    // key means is its plugin's business.
    nlohmann::json plugin_options = nlohmann::json::object();
    // Aggregates over the members, filled by the readers.
    int member_count = 0;
    int failed_count = 0;
    std::int64_t last_activity_unix_ms = 0;
};

// A page of SessionDatabase::ListGroups: ordered (last activity DESC, id ASC),
// so the cursor is a pair, exclusive, both halves together.
struct GroupsPage {
    int limit = 0;  // <= 0 means no limit
    std::optional<std::int64_t> before_last_activity;
    std::optional<std::string> before_id;
};

struct NewGroup {
    std::string name;  // already validated; "" is the caller's bug
    std::string project_root;
    std::string tool;
    std::string idempotency_key;
    std::optional<std::string> launched_by_session_id;
    std::optional<std::string> retention_class;
    // The user's display title, already normalized: stored 'explicit' when
    // set -- "" included, a user's choice of none -- so a generated one never
    // replaces it. nullopt: untitled.
    std::optional<std::string> title;
    // GroupRecord::plugin_options, already validated. A keyed create that
    // finds its group leaves that group's options as they are.
    nlohmann::json plugin_options = nlohmann::json::object();
};

// Folds `changes` into `options`, both plugin name -> JSON object: key by key
// (PLUGIN.KEY), a key in `changes` replacing the same key in `options`, and a
// null value removing it; a plugin left with no keys is dropped. What a
// group's options change by, and how a run's own options override its
// group's.
void MergePluginOptions(nlohmann::json& options, const nlohmann::json& changes);

// A top-level row the retention sweeper may expire: unpruned, with a class.
struct RetentionCandidate {
    std::string session_id;
    std::string project_root;
    std::string agent_preset;
    std::optional<std::string> retention_class;
    std::optional<std::string> group_id;
    // The group's status ("running", "done", ...), read in the same query so
    // the sweeper needs no GetGroup per group; nullopt with no group row.
    std::optional<std::string> group_status;
    std::int64_t created_at_unix_ms = 0;
    std::int64_t updated_at_unix_ms = 0;
    int message_count = 0;
};

// A session whose transcript a purge removes (or removed), with where its
// tool-output spills live.
struct PurgeTarget {
    std::string session_id;
    std::string project_root;
};

// The persisted compaction checkpoint: the current derived VIEW of a session's
// context, cached so a resume reconstructs the working set the live session had
// -- summary + everything after boundary_seq -- instead of re-summarizing from
// the full uncompacted transcript. NOT part of the conversation: `messages`
// stays the exact record of what was said, and this row is a cache of a view
// over it. Every compaction appends a record (scrollback renders them all);
// the ACTIVE record with the highest boundary_seq is the checkpoint. /clear
// deactivates, rewind below a record's position deletes it.
struct CompactionCheckpoint {
    std::string session_id;
    // The summary covers every message with seq <= boundary_seq; the working
    // set resumes with seq > boundary_seq.
    std::int64_t boundary_seq = 0;
    // The last message seq when the compaction ran: (boundary_seq, at_seq]
    // is the tail it kept verbatim.
    std::int64_t at_seq = 0;
    llm::Message summary;  // the synthetic User message at the head of the view
    std::int64_t created_at_unix_ms = 0;
};

// How a session's last turn ended, read off the run record columns
// (last_stop_reason, last_failure). A failure wins over any stop reason (a
// group's failed_count counts the same way); "end_turn" is done; any other
// stop reason without a failure is cut off; neither means no turn finished.
// The ordinals are the bits kSessionsPageSql tests (1 << ordinal); a
// static_assert at the bind keeps them together.
enum class OutcomeClass { kNone, kDone, kFailed, kCutOff };

struct ListSessionsFilter {
    std::optional<std::string> project_root{};  // nullopt = all dirs (include_all_dirs)

    // Bounded, because this grows forever otherwise: every session ever created,
    // each carrying its own COUNT(*) over the messages table, materialized into a
    // vector and then into a repeated proto field. GetMessages was carefully
    // keyset-paginated; the query beside it that also grows without bound was
    // not. Ordering is (updated_at DESC, id ASC), so the cursor is a pair.
    int limit = 0;                                    // <= 0 means no limit
    std::optional<std::int64_t> before_updated_at{};  // exclusive, with the id below
    std::optional<std::string> before_id{};

    // v13 filters (kSessionsPageSql's ?5..?8).
    bool roots_only = false;                   // fold launched runs and group members away
    // Ids roots_only leaves listed whatever they fold under (?14): the
    // SessionSupport host passes the live sessions -- the fold is for
    // stored rows.
    std::vector<std::string> fold_exempt{};
    std::optional<std::string> children_of{};  // the runs this id launched
    std::optional<std::string> group_id{};     // this group's members
    bool include_pruned = false;               // run records too
    // One unit: this session and every row under it (root_session_id), at
    // any depth (kSessionsPageSql's ?13).
    std::optional<std::string> root_session_id{};

    // An id-set filter: a row passes when its id is in `in`, or -- when
    // `or_not_in` is set -- when it is NOT in that set. The store knows
    // nothing of liveness; the RPC layer builds the live-state filter out of
    // this (the live ids in the asked states, or-not-in every live id for
    // "stored rows"). Unset = no id filter.
    struct IdFilter {
        std::vector<std::string> in;
        std::optional<std::vector<std::string>> or_not_in;
    };
    std::optional<IdFilter> ids{};
    // The last turn's outcome, by class (OR within the list); empty = any.
    // The classes are the run record's (RunOutcome) reading: see
    // OutcomeClass.
    std::vector<OutcomeClass> outcomes{};
    // Only these agent presets (exact names); empty = any.
    std::vector<std::string> agent_presets{};
};

// OpenOptions is a test seam: overriding the migration list lets tests inject a
// failing migration and assert the transactional-rollback invariant without any
// fault-injection machinery in production code.
struct OpenOptions {
    std::optional<std::vector<Migration>> migrations;
};

// The process-wide session store: one SQLite connection, one mutex.
//
// Every public method takes the lock, so concurrent session workers appending
// to different sessions serialize on it. That is deliberate -- an append is a
// sub-millisecond transaction against second-scale LLM turns, so contention is
// negligible, and a single writer removes every intra-process locking question
// SQLite would otherwise raise. busy_timeout still protects out-of-process
// readers -- ProbeSessionDatabase, which `minimal-server --check` runs beside
// a live server without this class's writer lock -- and WAL lets them read
// while it writes (see journal_mode() for a database that could not switch).
//
// Expensive pure computation over caller data runs OUTSIDE the lock; only the
// transaction and the timestamp allocation serialize. The JSON encode of an
// append (and of a compaction summary) happens before the lock is taken, and
// the JSON decode of a read happens after it is released -- holding mu_ through
// a multi-hundred-KB tool result's encode stalled every other session for the
// whole conversion. Each AppendMessage is one transaction: the insert, the
// discarded-tail reclaim on the fork path, the message_count bump, and the
// updated_at touch commit together or not at all. A crash or a failed write
// therefore leaves an exact prefix of the transcript -- never a torn row.
// (Default naming is NOT part of the append transaction; see SetDefaultName.)
class SessionDatabase {
public:
    static constexpr int kSchemaVersion = 20;  // NOLINT(readability-magic-numbers): the schema's own version

    // Opens (creating if needed) and migrates. Throws std::runtime_error on any
    // failure, including a database whose user_version is newer than this
    // binary understands -- that is fatal by design, not best-effort.
    explicit SessionDatabase(const std::filesystem::path& db_path, const OpenOptions& options = {});
    ~SessionDatabase();

    SessionDatabase(const SessionDatabase&) = delete;
    SessionDatabase& operator=(const SessionDatabase&) = delete;

    // Generates the session id (ULID). model is the session's model override
    // ("<provider>/<model>"), if the user named one at creation -- persisted
    // with the row so a resume keeps it. `links` (v13): origin, retention
    // class, launch link and group; with `links.child` (v17) the row joins its
    // launcher's unit. An unknown launched_by_session_id or group_id is an
    // error.
    SessionSummary CreateSession(std::string name, std::string project_root,
                                 std::string agent_preset,
                                 std::optional<std::string> model = std::nullopt,
                                 const SessionLinks& links = {});

    // One durable transcript row. Assigns the next per-session seq over the
    // ACTIVE transcript and returns it; bumps message_count; touches
    // updated_at. (The default name is set by SetDefaultName from the Session
    // layer, outside the append transaction.)
    // token_count is the assistant output count, 0 otherwise.
    //
    // THE FORK: the first append after a rewind reclaims the discarded tail --
    // the DELETE rides this transaction, so a crash before it keeps redo alive
    // and a crash after it leaves the fork standing, and the seq this method
    // assigns always continues the active sequence rather than landing above
    // rows the user rewound away.
    //
    // The seq is read back inside the transaction rather than computed by the
    // caller, because SQL is what assigns it -- anything else would be a second
    // opinion that the UNIQUE(session_id, seq) constraint exists to reject.
    //
    // attribution's empty fields are stored as NULL (unknown), never as ''.
    std::int64_t AppendMessage(const std::string& session_id, const llm::Message& message,
                               int token_count = 0, const MessageAttribution& attribution = {});

    // One entry of an atomic multi-message append. The message is borrowed and
    // must outlive the call.
    struct AppendEntry {
        const llm::Message* message;
        int token_count = 0;
        MessageAttribution attribution;
    };

    // Appends every entry, in order, inside ONE transaction (a tool round's
    // assistant message + its results). Returns the last assigned seq. Throws
    // with nothing written if any entry fails.
    std::int64_t AppendMessages(const std::string& session_id, std::span<const AppendEntry> entries);

    // Phase 5: the free-default-naming rule (first user text, made
    // label-shaped) moved to agent::Session, which computes the candidate and
    // calls this -- separate from AppendMessage's own transaction, since the
    // caller no longer HAS to name the session atomically with persisting the
    // message that inspired it (self-healing: a resumed session recomputes
    // the same candidate from the same seeded text against the same guard
    // below). Only takes effect while the session still has no name --
    // returns whether it did, so the caller can tell "already named" from
    // "just named" without a second query.
    bool SetDefaultName(const std::string& session_id, const std::string& name);

    // Renames the session row unconditionally -- no IsExplicitlyNamed guard
    // here; callers own their guard policy (the titler checks it, a user
    // rename does not). `name_source` records who renamed: 'observer' (the
    // titler seam) or 'explicit' (a user's /rename -- also what makes the
    // titler skip the session afterwards). Touches updated_at, like any
    // session edit. Returns false for an unknown id.
    bool UpdateSessionName(const std::string& session_id, const std::string& name,
                           std::string_view name_source = "observer");

    // Like UpdateSessionName, but atomically refuses a session with
    // name_source = 'explicit' inside the SQL itself, rather than leaving the
    // guard to a separate IsExplicitlyNamed check the caller performs first.
    // The titler seam used to do exactly that check-then-act, which races a
    // concurrent user /rename landing in between: the titler's stale
    // "not explicit yet" verdict let it clobber the rename that arrived after
    // its check but before its write. Returns false for an explicitly-named
    // or unknown session.
    bool UpdateSessionNameUnlessExplicit(const std::string& session_id, const std::string& name,
                                         std::string_view name_source = "observer");

    // Persists (or, with nullopt, clears) the session's model override. The
    // runtime half of the same record creation writes: /model goes through
    // here, resume reads the column back. Not part of any append transaction
    // -- a model switch is not transcript activity and must not touch
    // updated_at (the picker's sort key). Returns false for an unknown id.
    bool UpdateSessionModel(const std::string& session_id,
                            const std::optional<std::string>& model);

    // Replaces the preset a resume reopens the session with: a resume naming a
    // preset (the stored one deleted, or simply a different choice) makes that
    // choice stick for the next resume too. No updated_at touch, same
    // reasoning as UpdateSessionModel. Returns false for an unknown id.
    bool UpdateSessionAgentPreset(const std::string& session_id, const std::string& agent_preset);

    // True when the session was created WITH an explicit name
    // (CreateSessionRequest.name) rather than receiving the free default or a
    // later observer title. The rename seam consults this so an LLM titler can
    // never clobber a name the user chose. Pre-v6 rows backfill as '' -- "not
    // known to be explicit" -- which is the safe reading: those sessions are
    // old, and a titler only ever fires for a fresh session's first turn in
    // the process that created it.
    bool IsExplicitlyNamed(const std::string& session_id) const;
    // Deletes the session, every descendant, their messages, and their
    // compaction checkpoints. Messages go in CHUNKED sub-transactions (the
    // whole-transcript cascade used to hold mu_ for the entire delete);
    // returns true when the session existed. Deliberate tradeoff: a crash
    // mid-delete leaves the session row with a partial transcript rather than
    // all-or-nothing -- delete again to finish; the constructor's orphan sweep
    // cleans what a crash can orphan.
    //
    // `include_launched` (v13) also takes the runs this session launched, and
    // theirs, recursively -- the delete set is SubtreeIds(id, true).
    bool DeleteSession(const std::string& session_id, bool include_launched = true);

    // These rows, their messages and compactions -- no traversal of its own,
    // for a caller that computed (and reserved) the set itself. A run whose
    // launcher goes keeps its row, unlinked (SET NULL): it then tops a unit
    // of its own, what it launched re-rooted under it with depths recounted
    // -- so a caller deleting a unit passes the whole subtree (SubtreeIds). Returns how many of the listed rows existed.
    std::size_t DeleteSessions(const std::vector<std::string>& session_ids);

    // The session and every child session under it (its unit below it, over
    // launch links), and with `include_launched` every run it launched too,
    // recursively. Empty for an unknown id.
    std::vector<std::string> SubtreeIds(const std::string& session_id,
                                        bool include_launched) const;

    // What a full delete takes with the session: every session under it --
    // its child sessions and the runs launched anywhere under it, recursively
    // -- and, of those, the ones --keep-launched keeps (outside its unit).
    // Two tree walks: the RPC's detail read asks, not every GetSession.
    struct DeleteTree {
        int sessions = 0;
        int launched = 0;
    };
    DeleteTree CountDeleteTree(const std::string& session_id) const;

    // The sessions above this one over launch links, nearest first: its
    // launcher, that one's launcher, and so on. Empty for an unknown id or a
    // session nothing launched.
    std::vector<std::string> LauncherChain(const std::string& session_id) const;

    // --- v13: retention, run records, groups ---------------------------------

    // Sets a row's class and its source ("user", "group", ...). False for an
    // unknown id or a run record (nothing left to keep).
    bool SetRetention(const std::string& session_id, const std::string& retention_class,
                      std::string_view source);

    // The turn's outcome onto the row (the run record's content). A
    // result_json beyond kRunRecordResultCapBytes is dropped whole -- cutting
    // it would store invalid JSON. No updated_at touch: the
    // turn's own appends already moved it.
    // `pause_state`, when given, is stored in the same UPDATE: the session's
    // pause as the turn left it (a turn that ended paused owes its
    // continuation); nullopt leaves the column as it is.
    void RecordOutcome(const std::string& session_id, std::string_view stop_reason,
                       std::string_view failure, std::string_view result_json,
                       std::optional<PauseState> pause_state = std::nullopt);

    // The live session's pause state (Session's worker, between items, and
    // its teardown). No updated_at touch, as UpdateSessionModel. False for
    // an unknown id.
    bool UpdatePauseState(const std::string& session_id, PauseState pause_state);

    // Unpruned rows with a class other than keep, plus every unpruned member
    // of a group (a group expires as a unit, so the sweeper needs its keep
    // members too). `include_keep`: every unpruned row (a manual prune that
    // names keep). A child session is a row like any other: it expires by its
    // own class and its own last activity.
    //
    // `due_before` (class -> unix ms) narrows the rows outside a group to
    // those whose class it names and whose last activity is at or before
    // that class's mark: the sweeper's expiry test in SQL, so a pass does
    // not copy out every live row. Group members are returned regardless --
    // a group expires only when all of them do.
    std::vector<RetentionCandidate> ListRetentionCandidates(
        bool include_keep = false,
        const std::optional<std::map<std::string, std::int64_t>>& due_before = std::nullopt) const;

    // THE PURGE, step 1: marks each listed row pruned, in one transaction,
    // and returns every marked row. A row already pruned is returned again
    // (idempotent). Resume, fork and paging read the mark, so from here the
    // transcript is gone as far as any reader is concerned.
    std::vector<PurgeTarget> MarkPruned(const std::vector<std::string>& session_ids);
    // Step 2: the transcript rows (messages, compactions) of marked sessions,
    // in chunked sub-transactions. Idempotent.
    void PurgeTranscripts(const std::vector<std::string>& session_ids);
    // Marked rows that still hold transcript rows -- any message, discarded
    // or not, or a compaction: a purge a crash left half-done. The sweeper's
    // passes finish them.
    std::vector<PurgeTarget> UnfinishedPurges() const;

    // Groups. CreateGroup is idempotent by key: an existing group with the
    // same idempotency_key is returned with `created` false, its title as it
    // was. A name taken in the project gets "-" + the ULID's last
    // kGroupNameSuffixChars characters.
    GroupRecord CreateGroup(const NewGroup& group, bool* created = nullptr);
    std::optional<GroupRecord> GetGroup(const std::string& group_id) const;
    std::optional<GroupRecord> FindGroup(const std::string& project_root,
                                         const std::string& name) const;
    // Newest activity first; deleted groups only with include_deleted.
    std::vector<GroupRecord> ListGroups(const std::optional<std::string>& project_root,
                                        bool include_deleted, const GroupsPage& page = {}) const;
    // How many of `session_ids` belong to each of `group_ids`, in one query:
    // a listing's live members per group (absent: none).
    std::map<std::string, int> CountGroupMembersAmong(
        const std::vector<std::string>& group_ids,
        const std::vector<std::string>& session_ids) const;
    bool FinishGroup(const std::string& group_id, const std::string& status,
                     const std::string& output_path);
    // The group's class AND every member's (source "group"): retention acts
    // on the whole group.
    bool SetGroupRetention(const std::string& group_id, const std::string& retention_class);
    // Marks the group deleted (its row stays as the record). Its members are
    // the caller's to delete first -- it holds the reservations.
    bool MarkGroupDeleted(const std::string& group_id);
    // Undoes a MarkGroupDeleted whose delete was refused (a member is live):
    // the group goes on as it was.
    bool UnmarkGroupDeleted(const std::string& group_id);
    // A new public name, with CreateGroup's collision rule (another group of
    // that name in the home project: "-" + the ULID's tail). The ULID never
    // changes, and neither does the display title (UpdateGroupTitle's).
    // Returns the stored name; nullopt for an unknown id.
    std::optional<std::string> RenameGroup(const std::string& group_id,
                                           const std::string& name);
    // The display title, the user's: set (or, with "", cleared) whatever the
    // group had, and recorded 'explicit' so a generated title never replaces
    // it. Touches updated_at. False for an unknown or deleted group.
    bool UpdateGroupTitle(const std::string& group_id, const std::string& title);
    // A generated title ('observer'), only while the group has never had
    // one -- atomically, in the SQL, as UpdateSessionNameUnlessExplicit does
    // for sessions: a user's title landing first wins, and a group is titled
    // once. False for a titled, unknown or deleted group.
    bool SetGroupTitleIfUntitled(const std::string& group_id, const std::string& title);
    // Folds `changes` into the group's plugin options (MergePluginOptions),
    // in one transaction, so two concurrent changes both land. Touches
    // updated_at. False for an unknown or deleted group.
    bool UpdateGroupPluginOptions(const std::string& group_id, const nlohmann::json& changes);
    // The group's first member: its earliest-created top-level session
    // (ties by id) that still has its transcript -- the one whose first
    // message a title is made from. nullopt for a group with none.
    std::optional<std::string> FirstGroupMember(const std::string& group_id) const;
    // Joins existing ROOT sessions to the group, all or nothing: every id is
    // validated first (exists, top-level, not in another group); any refusal
    // leaves everything untouched and is described in `refusals` (one line
    // per id; the vector is replaced). A deleted group takes no members. A session already in this group is a no-op. A joining session
    // whose class came from the origin default adopts the group's class (when
    // the group has one), recorded as source "group"; a class a flag, preset
    // or user set stays.
    bool AddToGroup(const std::string& group_id, const std::vector<std::string>& session_ids,
                    std::vector<std::string>& refusals);
    // Removes a group row no session references -- the rollback of a group a
    // failed session creation made. False (row kept) once anything joined it.
    bool DeleteEmptyGroup(const std::string& group_id);

    // Checkpointing discipline. wal_autocheckpoint is DISABLED at open: the
    // default (checkpoint after every ~1000 WAL pages) made a committing append
    // synchronously absorb a checkpoint under mu_ -- tens of ms typical,
    // seconds on slow storage -- precisely on the tool-result path where the
    // payload is largest. Instead the session registry's reaper thread calls
    // MaybeRunPassiveCheckpoint() on the tick it already runs; a RESTART
    // checkpoint (PASSIVE never resets the log, which would grow without
    // bound) executes only once kCheckpointAppends appends have accumulated,
    // and a busy checkpoint loses nothing -- the frames stay; a later attempt
    // picks them up. A FAILED attempt also waits for another
    // kCheckpointAppends appends before retrying (retrying every tick would
    // hold mu_ behind a busy-timeout-bounded RESTART each time), so failures
    // are counted: checkpoint_failures() lets the wiring log a persistently
    // pinned WAL instead of the failure being silent.
    enum class CheckpointOutcome { kNotDue, kCompleted, kFailed };
    CheckpointOutcome MaybeRunPassiveCheckpoint();

    // Consecutive failed checkpoint attempts; reset to zero on success. The
    // reaper wiring logs these (with backoff) -- see MaybeRunPassiveCheckpoint.
    std::uint64_t checkpoint_failures() const {
        return checkpoint_failures_.load(std::memory_order_relaxed);
    }

    // The wal_autocheckpoint value this connection runs with (0 = the write
    // path never self-checkpoints; the reaper owns it, see above). The pragma
    // is PER-CONNECTION, not persisted -- a fresh connection reports SQLite's
    // default, which is why the invariant test cannot RawScalar the file.
    int wal_autocheckpoint() const;

    // The journal mode SQLite settled on at open, lowercase: "wal" unless the
    // switch did not take (a filesystem without WAL's shared memory, say).
    // Anything else still serves -- with synchronous=FULL and no checkpoints
    // -- but readers contend with the writer's locks instead of reading
    // beside it, so startup warns. Fixed after construction.
    const std::string& journal_mode() const { return journal_mode_; }

    // nullopt when the session does not exist. A STORE FAILURE (locked database,
    // I/O error, corruption) throws -- same ruling as SessionExists: answering
    // "no such session" for a session that is on disk is the one answer the
    // resume path cannot recover from.
    std::optional<SessionSummary> GetSession(const std::string& session_id) const;

    // Existence only. GetSession carries a COUNT(*) subquery over the whole
    // messages table, so using it as a presence check made every scrollback page
    // pay an O(n) count before the keyset seek that was supposed to make paging
    // independent of transcript length.
    bool SessionExists(const std::string& session_id) const;
    std::vector<SessionSummary> ListSessions(const ListSessionsFilter& filter) const;

    // Keyset page, descending by seq. before_seq is an exclusive upper bound;
    // nullopt means "start at the most recent". limit must be > 0.
    MessagePage GetMessagesPage(const std::string& session_id,
                                std::optional<std::int64_t> before_seq, int limit) const;

    // Keyset page, ASCENDING by seq: every active row with seq > after_seq.
    // The delta-fetch path (GetMessagesRequest.after_seq). limit must be > 0;
    // has_more is true when the (limit+1)-th row exists -- more NEWER rows,
    // not older ones.
    MessagePage GetMessagesPageAfter(const std::string& session_id, std::int64_t after_seq,
                                     int limit) const;

    // The session's entire transcript, ascending by seq. One-shot O(n) load --
    // resume is its only caller: the loop's working history is what gets sent
    // every turn, so a resumed session must hold it in memory exactly as a live
    // one does, and compaction bounds it from then on. Scrollback deliberately
    // never calls this; it pages.
    std::vector<StoredMessage> LoadMessages(const std::string& session_id) const;

    // The transcript tail after `after_seq` (exclusive), ascending. The
    // checkpoint-resume path: loading [checkpoint summary + this tail] keeps a
    // resumed long session's load proportional to the KEPT context, not to the
    // full transcript it outgrew. Same strictness contract as LoadMessages --
    // the most damaging place to return short is the working history.
    std::vector<StoredMessage> LoadMessagesFrom(const std::string& session_id,
                                                std::int64_t after_seq) const;

    // One ACTIVE message by exact seq; nullopt when the row does not exist or
    // is discarded. The rewind path's target validation reads through here: a
    // discarded or absent seq is not a rewindable position.
    std::optional<StoredMessage> LoadMessage(const std::string& session_id,
                                             std::int64_t seq) const;

    // MAX(seq) over the ACTIVE transcript, -1 when there are none. Discarded
    // rows are excluded so a resumed session's HistoryStore seeds its seq
    // accounting from the transcript the user actually sees. -1 means EMPTY,
    // never failed: a step failure throws, because -1 fed to LoadAfter(-1)
    // loads the entire transcript as "new" -- duplicated history.
    std::int64_t LastMessageSeq(const std::string& session_id) const;

    // --- Session traversal (rewind) ------------------------------------------

    // Marks every ACTIVE message with seq >= target_seq discarded. Returns how
    // many rows changed state (>= 1 for a valid target, which is itself
    // active). message_count is recomputed over the active set in the same
    // transaction, so the picker never counts a discarded tail, and every
    // checkpoint whose summary covers the cut (boundary_seq >= target_seq) is
    // deactivated with it, so no resume or fork can seed from one.
    // `active_last_seq`, when given, receives the active transcript's last seq
    // (LastMessageSeq) as of the same transaction -- a second read after the
    // commit could throw and report a refused rewind that already happened.
    std::int64_t SetDiscardedAfter(const std::string& session_id, std::int64_t target_seq,
                                   std::int64_t* active_last_seq = nullptr);

    // Restores every discarded message of this session. Returns how many rows
    // came back; zero means nothing to redo. The physical reclaim happens in
    // AppendMessage (see THE FORK above), so a zero here is final.
    // `active_last_seq` as SetDiscardedAfter's.
    std::int64_t UnmarkDiscarded(const std::string& session_id,
                                 std::int64_t* active_last_seq = nullptr);

    // --- Session fork ----------------------------------------------------------

    // Creates a NEW top-level session seeded with a verbatim copy of the
    // source's active transcript AS IT STANDS NOW (seqs carried over as-is --
    // seq spaces are per-session, and every read/append path works from
    // MAX(seq)+1 whatever the starting point). No tail is trimmed: the store
    // never holds a half-finished tool round (AppendRound commits the call
    // and its results together). The source is untouched: a fork is
    // read-only on it, and forking a LIVE session is safe because the whole
    // read runs in one transaction.
    //
    // One transaction: source validation (exists, not a run record), the new
    // row, the message copy, and the compaction-record copy (verbatim -- the
    // seqs they point at were copied verbatim too).
    // A non-empty `name` is explicit, like CreateSession's. An empty one names
    // the fork "fork of <source name>" (name_source 'default'), or leaves it
    // unnamed for the default-naming rule when the source has no name.
    // agent_preset_override replaces the inherited source preset in the child's
    // row when set, so the row always describes what the fork will run.
    SessionSummary ForkSession(const std::string& source_session_id, const std::string& name,
                               const std::optional<std::string>& agent_preset_override);

    // --- Compaction checkpoints (see CompactionCheckpoint above) -------------

    // Appends a record; at_seq is the session's last ACTIVE message seq at
    // insert time. Throws on I/O failure -- the CALLER (AgentLoop::Compact)
    // treats that as an optimization miss and carries on, because the
    // transcript itself is unaffected either way. Returns the stored
    // (at_seq, created_at) so the live event matches the paged record.
    CompactionStamp SaveCompactionCheckpoint(const std::string& session_id,
                                             std::int64_t boundary_seq,
                                             const llm::Message& summary,
                                             const CompactionMeta& meta = {});

    // /clear drops the working set; a checkpoint surviving it would resurrect
    // a summary of a conversation the user deliberately wiped from view. The
    // records are only deactivated -- scrollback still shows them.
    void ClearCompactionCheckpoint(const std::string& session_id);

    // Every record with at_seq in [from_seq, to_seq], ascending by at_seq,
    // active or not. Records past the active transcript (a rewound-away
    // branch not yet reclaimed) are excluded by the caller's seq range.
    std::vector<CompactionRecord> LoadCompactionRecords(const std::string& session_id,
                                                        std::int64_t from_seq,
                                                        std::int64_t to_seq) const;

    // nullopt = no checkpoint (a session that never compacted, or one from
    // before checkpoints existed -- those resume the old way, from the full
    // transcript).
    std::optional<CompactionCheckpoint> LoadCompactionCheckpoint(
        const std::string& session_id) const;

    // See SessionReader::GetMessages for both of these. A real cursor is taken
    // exactly; a bare `0` is rejected, because it used to mean "from the most
    // recent" and now means "before seq 0" -- and the implicit conversion would
    // silently rewrite every old call site rather than failing one.
    MessagePage GetMessagesPage(const std::string& session_id, std::int64_t before_seq,
                                int limit) const {
        return GetMessagesPage(session_id, std::optional<std::int64_t>(before_seq), limit);
    }
    MessagePage GetMessagesPage(const std::string& session_id, int before_seq,
                                int limit) const = delete;

    const std::filesystem::path& path() const { return path_; }

private:
    // Strictly increasing even when operations land in the same millisecond.
    // updated_at is the picker's sort key, and a tie would fall back to id
    // order -- random within a millisecond, since ULIDs break same-ms ties with
    // their entropy suffix. Bumping by 1 keeps activity order total; the drift
    // from wall clock is at most one ms per operation, which is invisible.
    std::int64_t NextTimestamp();

    sqlite3* db_ = nullptr;  // opaque here; the .cpp includes <sqlite3.h>
    // Held FIRST (acquired in the constructor before sqlite3_open) and
    // released LAST: the destructor closes db_ explicitly before returning, so
    // this member's own destructor -- which runs after, whatever its
    // declaration order relative to db_ -- always releases the lock only once
    // the database is closed. The database is never open while the lock file
    // does not name this process. Unique_ptr because <fcntl.h> stays out of
    // this header.
    std::unique_ptr<store::ExclusiveFileLock> lock_;
    mutable std::mutex mu_;
    std::filesystem::path path_;
    std::string journal_mode_;  // set once in the constructor
    std::int64_t last_ts_ = 0;  // guarded by mu_
    // The sessions a transcript purge is running on now, each with the stamp
    // its messages must land past (see DeleteTranscriptsChunked). Per session
    // and only while the purge runs: a stamp an earlier process wrote ahead of
    // the clock lifts that session's new messages, never last_ts_ -- moving
    // the database's clock would stamp every later session in the future and
    // stall time-based retention until the wall clock caught up.
    struct PurgeStampFloor {
        std::int64_t at = 0;
        int purges = 0;  // overlapping purges of one session
    };
    std::unordered_map<std::string, PurgeStampFloor> purge_stamp_floors_;  // guarded by mu_
    // Appends committed since the last checkpoint attempt (or open). Written
    // by AppendMessage's callers, read by the reaper; the counter alone must
    // not need mu_.
    std::atomic<int> appends_since_checkpoint_{0};
    std::atomic<std::uint64_t> checkpoint_failures_{0};
    // Cached prepared statements for the hot paths (appends, paging). Every
    // public method holds mu_, so the cache needs no lock of its own, and it is
    // mutable because the read paths (GetMessagesPage, GetSession) prepare on
    // first use too. Finalized in the destructor, before the connection closes.
    mutable std::unordered_map<std::string, sqlite3_stmt*> prepared_;  // guarded by mu_
};

// settings.json session_db_path -> concrete file. Empty means the default,
// DataDir()/sessions.db; a relative value resolves against DataDir() (never
// the cwd -- the server's cwd is not a stable concept); absolute is used as-is.
std::filesystem::path ResolveSessionDbPath(const std::string& configured);

}  // namespace minimal::session
