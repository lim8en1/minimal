#include "minimal/session/session_database.hpp"

#include <sqlite3.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fstream>
#include <functional>
#include <limits>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "minimal/common/config_paths.hpp"
#include "minimal/store/file_lock.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/store/sqlite_util.hpp"
#include "minimal/session/message_codec.hpp"
#include "minimal/session/ulid.hpp"
#include "minimal/session/policy.hpp"

// NOLINTBEGIN(readability-magic-numbers) -- SQLite positional parameter and
// result-column indices, facts of each statement's text. Judgment calls live
// in session/policy.hpp, never in this file.

namespace minimal::session {
namespace {

using store::BestEffortRollback;
using store::ExecChecked;
using common::NowMillis;
using store::Stmt;
using store::ThrowSqliteError;

// --- thinking blocks' provider record moves into provider_data (v15) -------
//
// The codec used to store a provider's replay record of a thinking block as
// two named keys beside its text, `signature` (written null when unset) and
// `data`. Now that record is opaque to core: one `provider_data`
// string, shaped by the provider that wrote it. The provider that wrote the
// two keys reads its provider_data as a JSON object of those same keys, so
// the rewrite moves them verbatim and needs to know nothing about them.
// Returns the rewritten row, or nullopt when it has nothing to move (which
// makes a second run over a migrated row a no-op).
std::optional<std::string> MoveThinkingRecordIntoProviderData(const std::string& content_json) {
    nlohmann::json doc = nlohmann::json::parse(content_json, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object()) return std::nullopt;
    const auto content = doc.find("content");
    if (content == doc.end() || !content->is_array()) return std::nullopt;
    bool changed = false;
    for (auto& block : *content) {
        if (!block.is_object()) continue;
        const auto type = block.find("type");
        if (type == block.end() || !type->is_string() || *type != "thinking") continue;
        // A block that already has provider_data never had the two keys set
        // by any writer; should one turn up anyway, its keys stay where they
        // are rather than be dropped or overwrite the record it has.
        const bool has_record = block.contains("provider_data");
        nlohmann::json record = nlohmann::json::object();
        for (const char* key : {"signature", "data"}) {
            const auto field = block.find(key);
            if (field == block.end()) continue;
            if (field->is_null()) {
                block.erase(field);
                changed = true;
            } else if (field->is_string() && !has_record) {
                record[key] = *field;
                block.erase(field);
                changed = true;
            }
        }
        if (!record.empty()) block["provider_data"] = record.dump();
    }
    if (!changed) return std::nullopt;
    return doc.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

// Runs the rewrite over every row of `table` whose `column` may hold a
// thinking block, kMigrationRowsPerChunk rows at a time: the chunk is read
// whole (no update interleaves with an open scan), then written back.
void RewriteThinkingRows(sqlite3* db, const std::string& table, const std::string& column) {
    const std::string select = "SELECT id, " + column + " FROM " + table + " WHERE id > ?1 AND " +
                               column + " LIKE '%\"thinking\"%' ORDER BY id LIMIT ?2;";
    const std::string update = "UPDATE " + table + " SET " + column + " = ?1 WHERE id = ?2;";
    const std::string context = "migration: thinking records in " + table;
    Stmt read(db, select.c_str(), context);
    Stmt write(db, update.c_str(), context);
    std::int64_t after = 0;
    std::vector<std::pair<std::int64_t, std::string>> chunk;
    chunk.reserve(kMigrationRowsPerChunk);
    while (true) {
        chunk.clear();
        sqlite3_reset(read.stmt);
        sqlite3_bind_int64(read.stmt, 1, after);
        sqlite3_bind_int(read.stmt, 2, kMigrationRowsPerChunk);
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(read.stmt)) == SQLITE_ROW) {
            const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(read.stmt, 1));
            chunk.emplace_back(sqlite3_column_int64(read.stmt, 0),
                               text ? std::string(text, static_cast<std::size_t>(
                                                            sqlite3_column_bytes(read.stmt, 1)))
                                    : std::string());
        }
        if (rc != SQLITE_DONE) ThrowSqliteError(db, context);
        sqlite3_reset(read.stmt);
        for (const auto& [id, json] : chunk) {
            const auto rewritten = MoveThinkingRecordIntoProviderData(json);
            if (!rewritten) continue;
            sqlite3_reset(write.stmt);
            sqlite3_bind_text(write.stmt, 1, rewritten->data(), static_cast<int>(rewritten->size()),
                              SQLITE_STATIC);
            sqlite3_bind_int64(write.stmt, 2, id);
            if (sqlite3_step(write.stmt) != SQLITE_DONE) ThrowSqliteError(db, context);
            // Bound SQLITE_STATIC to `rewritten`, which dies with this
            // iteration: unbound now, never left pointing at freed memory.
            sqlite3_reset(write.stmt);
            sqlite3_clear_bindings(write.stmt);
        }
        if (chunk.size() < static_cast<std::size_t>(kMigrationRowsPerChunk)) return;
        after = chunk.back().first;
    }
}

void MoveThinkingRecords(sqlite3* db) {
    RewriteThinkingRows(db, "messages", "content_json");
    RewriteThinkingRows(db, "compactions", "summary_content_json");
}

const std::vector<Migration>& DefaultMigrationsImpl() {
    static const std::vector<Migration> migrations = {{
        {1,
         {
             "CREATE TABLE sessions ("
             "  id TEXT PRIMARY KEY,"
             "  parent_session_id TEXT REFERENCES sessions(id) ON DELETE CASCADE,"
             "  name TEXT NOT NULL DEFAULT '',"
             "  project_root TEXT NOT NULL,"
             "  agent_preset TEXT NOT NULL,"
             "  created_at INTEGER NOT NULL,"
             "  updated_at INTEGER NOT NULL"
             ");",
             // UNIQUE(session_id, seq) is the (session_id, seq) index keyset
             // pagination queries against; a separate CREATE INDEX would be a
             // duplicate.
             "CREATE TABLE messages ("
             "  id INTEGER PRIMARY KEY,"
             "  session_id TEXT NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,"
             "  seq INTEGER NOT NULL,"
             "  role TEXT NOT NULL,"
             "  content_json TEXT NOT NULL,"
             "  token_count INTEGER NOT NULL DEFAULT 0,"
             "  created_at INTEGER NOT NULL,"
             "  UNIQUE (session_id, seq)"
              ");",
          }},
        // message_count as a maintained column. ListSessions/GetSession used to
        // pay a correlated COUNT(*) per session row, which is O(total messages)
        // for the page -- exactly the growth pattern the picker's keyset cursor
        // exists to avoid. The count is bumped in the append transaction, so it
        // is exact, and the migration backfills from the rows that exist.
        {2,
         {
             "ALTER TABLE sessions ADD COLUMN message_count INTEGER NOT NULL DEFAULT 0;",
             "UPDATE sessions SET message_count ="
             " (SELECT COUNT(*) FROM messages WHERE messages.session_id = sessions.id);",
         }},
        // The indexes the session picker's keyset cursor has always assumed.
        //
        // §11.8 made the MESSAGE cursor a real seek; the SESSION cursor was
        // still a full scan plus a temp b-tree sort on every page, because
        // nothing indexed (updated_at, id) -- so the predicate filtered rather
        // than sought and paging the picker stayed O(total sessions) per page,
        // which is the exact growth the cursor exists to remove. DESC/ASC in the
        // index matches the ORDER BY so the sort disappears too.
        //
        // The second is the canonical unindexed-foreign-key case: with
        // foreign_keys=ON and ON DELETE CASCADE on the self-reference, every
        // DELETE FROM sessions full-scanned the table looking for children.
        {3,
         {
             "CREATE INDEX IF NOT EXISTS idx_sessions_activity"
             " ON sessions(updated_at DESC, id ASC);",
             "CREATE INDEX IF NOT EXISTS idx_sessions_parent"
             " ON sessions(parent_session_id);",
         }},
        // The persisted compaction checkpoint (see CompactionCheckpoint): the
        // derived VIEW of a session's context, cached so a resume reconstructs
        // [summary + tail] instead of re-summarizing the whole uncompacted
        // transcript -- which for a transcript well beyond the model window
        // could not even fit its own summarization request. A cache of view
        // state, deliberately NOT a message row: `messages` stays the exact
        // record of what was said, scrollback is untouched, and the
        // "compaction never mutates persisted history" rule survives verbatim.
        // ON DELETE CASCADE does the session-deletion cleanup; /clear is the
        // one explicit invalidation (ClearCompactionCheckpoint).
        {4,
         {
             "CREATE TABLE compactions ("
             "  session_id TEXT PRIMARY KEY REFERENCES sessions(id) ON DELETE CASCADE,"
             "  boundary_seq INTEGER NOT NULL,"
             "  summary_content_json TEXT NOT NULL,"
             "  created_at INTEGER NOT NULL"
             ");",
         }},
        // Session traversal (rewind). A discarded row is still stored -- the
        // flag is what keeps redo possible -- but every reader filters it, so
        // scrollback, resume and the compaction boundary all see exactly the
        // active transcript. The index serves both this flag's two query
        // shapes: the mark/unmark scans (session_id, discarded) and the
        // active-only reads that also bound seq. Rows are physically reclaimed
        // by the first append after the rewind (see AppendMessage).
        {5,
         {
             "ALTER TABLE messages ADD COLUMN discarded INTEGER NOT NULL DEFAULT 0;",
             "CREATE INDEX IF NOT EXISTS idx_messages_active"
             " ON messages(session_id, discarded, seq);",
         }},
        // Where a session's name came from: 'explicit' (the user named it at
        // creation), 'default' (the free first-user-text rule), 'observer' (a
        // plugin -- the LLM titler -- set it later). The rename seam checks
        // this so a generated title can never clobber a name the user chose;
        // the in-memory alternative was considered and rejected because the
        // column also records the fact permanently, at the cost of one ALTER.
        // Pre-v6 rows backfill '' -- not known to be explicit, which is the
        // safe reading (see IsExplicitlyNamed).
        {6,
         {
             "ALTER TABLE sessions ADD COLUMN name_source TEXT NOT NULL DEFAULT '';",
         }},
        // Session fork provenance. Deliberately NOT parent_session_id, which
        // means "subagent" everywhere; a fork is a top-level peer. SET NULL on
        // source deletion: provenance is informational, not a lifecycle edge.
        {7,
         {
             "ALTER TABLE sessions ADD COLUMN forked_from_session_id TEXT"
             " REFERENCES sessions(id) ON DELETE SET NULL;",
         }},
        // The session's model override, as the full "<provider>/<model>"
        // reference the user chose (NULL when they never did -- the preset
        // then decides, which is what absence must mean on resume too).
        // Before v8 the override lived only in server memory, so a /model
        // choice was silently dropped by a server restart: resume
        // re-resolved the preset and its default model won. Pre-v8 rows
        // backfill NULL, which reads as "no override" -- the old sessions
        // genuinely never had one.
        {8,
         {
             "ALTER TABLE sessions ADD COLUMN model TEXT;",
         }},
        // Per-message attribution: the agent preset and "<provider>/<model>"
        // that produced an assistant row. The session row's agent_preset and
        // model are only the CURRENT sticky choice -- /agent, /model and
        // per-turn overrides all change what a later row ran on, so without
        // these the transcript could not say who said what. NULL = unknown:
        // every pre-v9 row, and every user/tool-result row by design.
        {9,
         {
             "ALTER TABLE messages ADD COLUMN agent_preset TEXT;",
             "ALTER TABLE messages ADD COLUMN model TEXT;",
         }},
        // The session's subagent-model override, as the full
        // "<provider>/<model>" reference the user chose for spawned children
        // (NULL when they never did -- children then inherit the parent's
        // model, which is what absence must mean on resume too). Follows the
        // v8 pattern exactly; pre-v10 rows backfill NULL, which reads as "no
        // override" -- the old sessions genuinely never had one. No longer
        // read or written: the choice is the subagents plugin's own state now.
        {10,
         {
             "ALTER TABLE sessions ADD COLUMN subagent_model TEXT;",
         }},
        // Every compaction becomes a record, not a latest-wins checkpoint:
        // scrollback renders each one where it happened (at_seq -- the last
        // active message seq when it ran), with the token figures that make
        // it legible. `active` separates "the checkpoint resume seeds from"
        // (highest boundary among active rows) from "what scrollback shows":
        // /clear deactivates, it no longer deletes. SQLite cannot drop a
        // PRIMARY KEY in place, hence the rebuild. Pre-v11 rows backfill
        // at_seq = boundary_seq (the only position known) and zero figures.
        {11,
         {
             "CREATE TABLE compactions_v11 ("
             "  id INTEGER PRIMARY KEY,"
             "  session_id TEXT NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,"
             "  boundary_seq INTEGER NOT NULL,"
             "  at_seq INTEGER NOT NULL,"
             "  summary_content_json TEXT NOT NULL,"
             "  folded_messages INTEGER NOT NULL DEFAULT 0,"
             "  tokens_before INTEGER NOT NULL DEFAULT 0,"
             "  tokens_after INTEGER NOT NULL DEFAULT 0,"
             "  trigger_kind TEXT NOT NULL DEFAULT '',"
             "  warning TEXT NOT NULL DEFAULT '',"
             "  skipped INTEGER NOT NULL DEFAULT 0,"
             "  active INTEGER NOT NULL DEFAULT 1,"
             "  created_at INTEGER NOT NULL"
             ");",
             "INSERT INTO compactions_v11 (session_id, boundary_seq, at_seq,"
             " summary_content_json, created_at)"
             " SELECT session_id, boundary_seq, boundary_seq, summary_content_json, created_at"
             " FROM compactions;",
             "DROP TABLE compactions;",
             "ALTER TABLE compactions_v11 RENAME TO compactions;",
             "CREATE INDEX IF NOT EXISTS idx_compactions_session"
             " ON compactions(session_id, at_seq);",
         }},
        // The backend-reported context size before a compaction, beside the
        // bytes/4 estimates: the status bar's basis, so a resumed scrollback
        // row and an export show the same figure the live event carried.
        // Pre-v12 rows backfill 0, which reads as "none reported".
        {12,
         {
             "ALTER TABLE compactions ADD COLUMN reported_tokens_before INTEGER NOT NULL"
             " DEFAULT 0;",
         }},
        // Session management: launch links, run groups, retention classes,
        // run records. Additive only, so every v12 row survives as it was.
        //   - launched_by_session_id: the session whose process launched this
        //     run (SET NULL: provenance, and the launcher's delete takes its
        //     runs explicitly, not through a cascade).
        //   - groups + group_id: a run's sessions, under one public name per
        //     home project. SET NULL: a group row is a record and is never
        //     removed while members point at it, but the FK must not cascade.
        //   - retention_class/retention_source: the class NAME, resolved to a
        //     duration at sweep time. Every pre-v13 top-level row backfills
        //     'keep': an upgrade must never make anything expire.
        //   - pruned_at + the last_* outcome columns: a purged row is the run
        //     record, so no separate table.
        {13,
         {
             "CREATE TABLE groups ("
             "  id TEXT PRIMARY KEY,"
             "  name TEXT NOT NULL,"
             "  project_root TEXT NOT NULL,"
             "  tool TEXT NOT NULL DEFAULT '',"
             "  idempotency_key TEXT,"
             "  launched_by_session_id TEXT REFERENCES sessions(id) ON DELETE SET NULL,"
             "  status TEXT NOT NULL DEFAULT 'running',"
             "  output_path TEXT NOT NULL DEFAULT '',"
             "  retention_class TEXT,"
             "  deleted_at INTEGER,"
             "  created_at INTEGER NOT NULL,"
             "  updated_at INTEGER NOT NULL"
             ");",
             "CREATE UNIQUE INDEX idx_groups_name ON groups(project_root, name);",
             "CREATE UNIQUE INDEX idx_groups_key ON groups(idempotency_key)"
             " WHERE idempotency_key IS NOT NULL;",
             "ALTER TABLE sessions ADD COLUMN launched_by_session_id TEXT"
             " REFERENCES sessions(id) ON DELETE SET NULL;",
             "ALTER TABLE sessions ADD COLUMN group_id TEXT"
             " REFERENCES groups(id) ON DELETE SET NULL;",
             "ALTER TABLE sessions ADD COLUMN origin TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE sessions ADD COLUMN retention_class TEXT;",
             "ALTER TABLE sessions ADD COLUMN retention_source TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE sessions ADD COLUMN pruned_at INTEGER;",
             "ALTER TABLE sessions ADD COLUMN last_stop_reason TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE sessions ADD COLUMN last_result_json TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE sessions ADD COLUMN last_failure TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE sessions ADD COLUMN turn_count INTEGER NOT NULL DEFAULT 0;",
             "UPDATE sessions SET retention_class = 'keep', retention_source = 'default'"
             " WHERE parent_session_id IS NULL;",
             // The two new FK columns, for the same reason v3 indexed the
             // parent edge: every DELETE FROM sessions otherwise full-scans
             // for rows pointing at the deleted one, and the children view
             // and group listing look rows up by them.
             "CREATE INDEX idx_sessions_launched ON sessions(launched_by_session_id);",
             "CREATE INDEX idx_sessions_group ON sessions(group_id);",
             // The sweeper's candidate scan touches only rows that can expire.
             "CREATE INDEX idx_sessions_retention ON sessions(retention_class)"
             " WHERE parent_session_id IS NULL AND pruned_at IS NULL;",
         }},
        // A group's display title, beside its public name: the slug is what
        // people type and scripts parse, so it never changes on its own; the
        // title is what lists show, generated from the first member's first
        // message (a plugin, through core.session_support) or set by the user.
        // title_source mirrors sessions.name_source: '' (never titled),
        // 'observer' (generated -- once, never over another title) or
        // 'explicit' (the user's, never overwritten). Pre-v14 groups backfill
        // '' and '': untitled, so lists show their name exactly as before.
        {14,
         {
             "ALTER TABLE groups ADD COLUMN title TEXT NOT NULL DEFAULT '';",
             "ALTER TABLE groups ADD COLUMN title_source TEXT NOT NULL DEFAULT '';",
         }},
        // A thinking block's provider record (the named signature/data keys)
        // becomes its opaque provider_data. Rows only: no schema change.
        {15, {}, &MoveThinkingRecords},
        // Plugin options a group's members inherit (`group create
        // --plugin-option`, `group options`): a JSON object, plugin name ->
        // that plugin's options, stored as text and never interpreted here.
        // Pre-v16 groups backfill '{}': none, so their runs start as before.
        {16,
         {
             "ALTER TABLE groups ADD COLUMN plugin_options TEXT NOT NULL DEFAULT '{}';",
         }},
        // One link (design B): a child session is a launched run its launcher
        // owns while its task runs, so parent_session_id becomes
        // launched_by_session_id, and a child is a session like any other --
        // its own retention, resumable, forkable, listed under its launcher.
        //   - root_session_id/depth: where a child sits in the unit it runs
        //     in (the top-level session above it; 1 = that session's own
        //     child), so a continued or resumed child keeps its place and a
        //     unit's subtree is one indexed read. NULL/0 for everything else.
        //   - The chains are walked FIRST, from every row with no parent (or
        //     one whose parent row is gone: it heads its own unit) down the
        //     parent edges, while those edges still say which rows were
        //     children; only then do the links move. A cycle has no head and
        //     no store write makes one.
        //   - A child's retention becomes its root's class, source
        //     'inherited': it no longer follows its root, it expires on its
        //     own clock. Pre-v13 children (origin '') become 'subagent'.
        //   - parent_session_id is left NULL everywhere, to be dropped later;
        //     the retention index no longer filters on it.
        {17,
         {
             "ALTER TABLE sessions ADD COLUMN root_session_id TEXT"
             " REFERENCES sessions(id) ON DELETE SET NULL;",
             "ALTER TABLE sessions ADD COLUMN depth INTEGER NOT NULL DEFAULT 0;",
             "CREATE TEMP TABLE v17_units AS"
             " WITH RECURSIVE chain(id, root, depth) AS ("
             "  SELECT id, id, 0 FROM sessions WHERE parent_session_id IS NULL"
             "   OR parent_session_id NOT IN (SELECT id FROM sessions)"
             "  UNION ALL"
             "  SELECT s.id, c.root, c.depth + 1 FROM sessions s"
             "   JOIN chain c ON s.parent_session_id = c.id"
             " ) SELECT id, root, depth FROM chain WHERE depth > 0;",
             "UPDATE sessions SET root_session_id = u.root, depth = u.depth,"
             " launched_by_session_id = sessions.parent_session_id,"
             " retention_class = r.retention_class, retention_source = 'inherited',"
             " origin = CASE WHEN sessions.origin = '' THEN 'subagent' ELSE sessions.origin END"
             " FROM v17_units u JOIN sessions r ON r.id = u.root"
             " WHERE u.id = sessions.id;",
             "DROP TABLE v17_units;",
             "UPDATE sessions SET parent_session_id = NULL WHERE parent_session_id IS NOT NULL;",
             "CREATE INDEX idx_sessions_root ON sessions(root_session_id);",
             "DROP INDEX idx_sessions_retention;",
             "CREATE INDEX idx_sessions_retention ON sessions(retention_class)"
             " WHERE pruned_at IS NULL;",
         }},
        // Who sent a USER row another session's model wrote: the launcher of
        // a child's task, at its start and at each continue. A client labels
        // that row as the launcher's, not the person's. NULL = typed at the
        // session (or unknown): every pre-v18 row.
        {18,
         {
             "ALTER TABLE messages ADD COLUMN sent_by TEXT;",
         }},
        // A child's system prefix: the name of the prompt its starter put
        // ahead of its preset (prompts/<name>.md), so a resume and /agent in
        // its tab keep it. '' = none: every pre-v19 row (a child resumed
        // from one runs without the prefix, as it did before).
        {19,
         {
             "ALTER TABLE sessions ADD COLUMN system_prefix_prompt TEXT NOT NULL DEFAULT '';",
         }},
        // The live session's pause state, as its worker last wrote it
        // (PauseState), so a session reopened after any close -- idle exit,
        // SIGTERM, the reaper -- comes back paused. 0 = not paused: every
        // pre-v20 row, which is what such a row means.
        {20,
         {
             "ALTER TABLE sessions ADD COLUMN pause_state INTEGER NOT NULL DEFAULT 0;",
         }},
    }};
    // The invariant the version arithmetic depends on, checked where the list
    // is built: kSchemaVersion is the TARGET of ApplyMigrations, so it must
    // name the LAST migration's version. A migration added without the bump
    // (or a bump without its migration) would otherwise set user_version past
    // statements that never ran -- re-applied or skipped forever, silently.
    // Custom lists injected through OpenOptions (the test seam) are exempt:
    // they exist to exercise partial histories against a chosen target.
    if (migrations.empty() || migrations.back().version != SessionDatabase::kSchemaVersion) {
        throw std::runtime_error(
            "DefaultMigrations does not end at kSchemaVersion (" +
            std::to_string(SessionDatabase::kSchemaVersion) + ") -- a migration was added "
            "without the schema-version bump, or the bump landed without its migration");
    }
    return migrations;
}

// The terminating code of a row loop, checked. `while (step() == SQLITE_ROW)`
// exits on SQLITE_DONE and equally on SQLITE_BUSY, SQLITE_IOERR and
// SQLITE_CORRUPT -- so a mid-scan failure returned a SHORT result that every
// caller read as a complete one. On the resume path that is a transcript with a
// hole in it, which the loop then continues appending to at MAX(seq)+1; on the
// scrollback path it is a truncated page rendered as the top of the
// conversation. The JSON decode below these loops is strict about a row it
// cannot parse, which made the strict half a guard over the lax half's output.
void CheckRowLoopEnd(sqlite3* db, int rc, const std::string& context) {
    if (rc != SQLITE_DONE) ThrowSqliteError(db, context);
}

// The schema version the database records. A step ERROR is not "version 0":
// silently treating it as 0 would re-run every migration and die on the first
// CREATE TABLE with a "table already exists" that names the wrong disease.
// PRAGMA user_version yields exactly one row, so SQLITE_DONE is the only
// non-row success.
int ReadUserVersion(sqlite3* db) {
    Stmt stmt(db, "PRAGMA user_version;", "failed to read schema version");
    const int rc = sqlite3_step(stmt.stmt);
    if (rc == SQLITE_ROW) return sqlite3_column_int(stmt.stmt, 0);
    CheckRowLoopEnd(db, rc, "failed to read schema version");
    return 0;
}

std::string NewerSchemaError(int current, int target) {
    return "session database schema version " + std::to_string(current) +
           " is newer than this binary understands (" + std::to_string(target) +
           "); refusing to open -- do not downgrade over a newer database";
}

// Reads user_version, refuses a database ahead of this binary, and applies every
// pending migration inside one transaction. A failure anywhere rolls back to the
// version the database was opened at -- never a half-applied schema.
void ApplyMigrations(sqlite3* db, int target_version, const std::vector<Migration>& migrations) {
    // The list is checked before any I/O: it is a compile-time-ish invariant of
    // the caller, not a property of this database.
    int last_seen = 0;
    for (const auto& migration : migrations) {
        if (migration.version <= last_seen) {
            throw std::runtime_error("migration list is not strictly increasing in version");
        }
        last_seen = migration.version;
    }

    // IMMEDIATE FIRST, then read the version INSIDE the transaction. Reading it
    // outside was a time-of-check/time-of-use race: two processes starting
    // together could both see 0, both try to apply v1, and the loser would fail
    // to start with "table already exists". Narrow today, but the client
    // auto-spawn that is deferred out of Milestone A is exactly what makes two
    // concurrent starts routine.
    //
    // IMMEDIATE also takes the write lock up front, so the busy timeout applies
    // to the whole migration rather than only its first statement -- which is
    // what gives the loser of that race something to wait on instead of an error.
    ExecChecked(db, "BEGIN IMMEDIATE;", "failed to begin migration");
    try {
        const int current = ReadUserVersion(db);
        if (current > target_version) {
            throw std::runtime_error(NewerSchemaError(current, target_version));
        }

        std::vector<const Migration*> pending;
        for (const auto& migration : migrations) {
            if (migration.version > current) pending.push_back(&migration);
        }
        if (pending.empty()) {
            ExecChecked(db, "COMMIT;", "failed to close the migration check");
            return;
        }

        for (const auto* migration : pending) {
            for (const auto& statement : migration->statements) {
                ExecChecked(db, statement.c_str(), "migration v" + std::to_string(migration->version));
            }
            if (migration->rewrite) migration->rewrite(db);
        }
        ExecChecked(db, ("PRAGMA user_version = " + std::to_string(target_version) + ";").c_str(),
                    "failed to record schema version");
        ExecChecked(db, "COMMIT;", "failed to commit migration");
    } catch (...) {
        store::BestEffortRollback(db);
        throw;
    }
}

// Reuses a prepared statement across calls. sqlite3_prepare is cheap next to
// the work most statements do, but AppendMessage runs four of them per message
// on the path every turn pays, so the hot ones live in SessionDatabase's cache.
// Every public method holds mu_, so the cache needs no lock of its own. Reset
// (never finalize) on scope exit: the statement object stays owned by the
// cache, which finalizes it when the database closes.
class CachedStmt {
public:
    CachedStmt(sqlite3* db, std::unordered_map<std::string, sqlite3_stmt*>& cache,
               const char* sql, const std::string& context) {
        const std::string key(sql);
        auto it = cache.find(key);
        if (it == cache.end()) {
            sqlite3_stmt* fresh = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &fresh, nullptr) != SQLITE_OK) {
                ThrowSqliteError(db, context);
            }
            it = cache.emplace(key, fresh).first;
        } else {
            sqlite3_reset(it->second);
            sqlite3_clear_bindings(it->second);
        }
        stmt = it->second;
    }
    // Reset AND clear. Reset alone left the last call's bound pointers in the
    // cached statement until its next use -- harmless while every binding was
    // SQLITE_TRANSIENT (SQLite owned copies), but AppendMessage now binds
    // content_json as SQLITE_STATIC, and a dangling borrowed pointer parked in a
    // long-lived statement is not something to leave to "nothing steps it".
    ~CachedStmt() {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }
    CachedStmt(const CachedStmt&) = delete;
    CachedStmt& operator=(const CachedStmt&) = delete;

    sqlite3_stmt* stmt = nullptr;
};

// Shape shared by every "seq, content_json, token_count, created_at" query --
// collected raw under mu_, decoded (the expensive JSON parse) outside it.
struct RawRow {
    std::int64_t seq;
    std::string json;
    int token_count;
    std::int64_t created_at;
    MessageAttribution attribution;
};

// A nullable TEXT column as a string: NULL (unknown) reads back as "".
std::string ColumnTextOrEmpty(sqlite3_stmt* stmt, int column) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
    return text != nullptr ? std::string(text) : std::string();
}

// Binds a string as TEXT, or NULL when empty -- the column's "unknown".
void BindTextOrNull(sqlite3_stmt* stmt, int index, const std::string& value) {
    if (value.empty()) {
        sqlite3_bind_null(stmt, index);
    } else {
        sqlite3_bind_text(stmt, index, value.c_str(), -1, SQLITE_TRANSIENT);
    }
}

// The collect half: steps a prepared, already-bound statement of the
// "seq, content_json, token_count, created_at, agent_preset, model, sent_by" shape to completion. Must be
// called with mu_ held; `context` names the caller's own error message so a
// step failure still reads as theirs.
std::vector<RawRow> CollectRows(sqlite3_stmt* stmt, sqlite3* db, const std::string& context) {
    std::vector<RawRow> rows;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        RawRow row;
        row.seq = sqlite3_column_int64(stmt, 0);
        // Or-empty: a NULL json (sqlite3_column_text's nullptr) constructing a
        // std::string is undefined; empty fails the decoder instead.
        row.json = ColumnTextOrEmpty(stmt, 1);
        row.token_count = sqlite3_column_int(stmt, 2);
        row.created_at = sqlite3_column_int64(stmt, 3);
        row.attribution.agent_preset = ColumnTextOrEmpty(stmt, 4);
        row.attribution.model = ColumnTextOrEmpty(stmt, 5);
        row.attribution.sent_by = ColumnTextOrEmpty(stmt, 6);
        rows.push_back(std::move(row));
    }
    CheckRowLoopEnd(db, rc, context);
    return rows;
}

// The decode half: strict, meant to run OUTSIDE mu_ -- the JSON parse is the
// expensive part of a large resume or page, and holding the one database
// mutex through it would stall every other session's appends and reads.
StoredMessage DecodeRow(RawRow&& row) {
    StoredMessage stored;
    stored.seq = row.seq;
    nlohmann::json doc = nlohmann::json::parse(row.json);
    row.json = std::string();  // freed before the decode, not with the caller's row batch
    stored.message = JsonToMessage(std::move(doc));
    stored.token_count = row.token_count;
    stored.created_at_unix_ms = row.created_at;
    stored.attribution = std::move(row.attribution);
    return stored;
}

std::vector<StoredMessage> DecodeRows(std::vector<RawRow> rows) {
    std::vector<StoredMessage> out;
    out.reserve(rows.size());
    for (auto& row : rows) out.push_back(DecodeRow(std::move(row)));
    return out;
}

// One sessions row -> SessionSummary. Column order is the contract shared by
// GetSession and kSessionsPageSql (0..25); the two used to carry their own
// copies of this mapping, and the list query's copy silently lagged the
// columns the detail query grew (fork source, model overrides).
SessionSummary ReadSummaryRow(sqlite3_stmt* stmt) {
    const auto text = [stmt](int column) {
        return reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
    };
    const auto optional_text = [stmt, &text](int column) -> std::optional<std::string> {
        if (sqlite3_column_type(stmt, column) != SQLITE_TEXT) return std::nullopt;
        return std::string(text(column));
    };
    SessionSummary summary;
    summary.session_id = text(0);
    summary.root_session_id = optional_text(1);
    summary.name = text(2);
    summary.name_source = text(3);
    summary.project_root = text(4);
    summary.agent_preset = text(5);
    summary.created_at_unix_ms = sqlite3_column_int64(stmt, 6);
    summary.updated_at_unix_ms = sqlite3_column_int64(stmt, 7);
    summary.message_count = sqlite3_column_int(stmt, 8);
    if (auto forked = optional_text(9)) summary.forked_from_session_id = std::move(*forked);
    if (auto model = optional_text(10)) summary.model = std::move(*model);
    summary.launched_by_session_id = optional_text(11);
    summary.group_id = optional_text(12);
    summary.origin = text(13);
    summary.retention_class = optional_text(14);
    summary.retention_source = text(15);
    if (sqlite3_column_type(stmt, 16) != SQLITE_NULL) {
        summary.pruned_at_unix_ms = sqlite3_column_int64(stmt, 16);
    }
    summary.last_stop_reason = text(17);
    summary.last_failure = text(18);
    summary.turn_count = sqlite3_column_int(stmt, 19);
    summary.group_name = optional_text(20).value_or("");
    summary.group_project_root = optional_text(21).value_or("");
    summary.child_count = sqlite3_column_int(stmt, 22);
    summary.launched_count = sqlite3_column_int(stmt, 23);
    summary.group_title = optional_text(24).value_or("");
    summary.depth = sqlite3_column_int(stmt, 25);
    return summary;
}

// The kSessionsPageSql column list for one row by id, plus last_result_json,
// system_prefix_prompt and pause_state (columns 26-28), which only the
// detail read carries.
constexpr const char* kGetSessionSql =
    "SELECT s.id, s.root_session_id, s.name, s.name_source, s.project_root,"
    " s.agent_preset, s.created_at, s.updated_at, s.message_count,"
    " s.forked_from_session_id, s.model,"
    " s.launched_by_session_id, s.group_id, s.origin, s.retention_class,"
    " s.retention_source, s.pruned_at, s.last_stop_reason, s.last_failure, s.turn_count,"
    " g.name, g.project_root,"
    " (SELECT COUNT(*) FROM sessions c WHERE c.launched_by_session_id = s.id),"
    " (SELECT COUNT(*) FROM sessions c WHERE c.launched_by_session_id = s.id"
    "  AND c.root_session_id IS NULL),"
    " g.title, s.depth, s.last_result_json, s.system_prefix_prompt, s.pause_state"
    " FROM sessions s LEFT JOIN groups g ON g.id = s.group_id WHERE s.id = ?;";

// One groups row plus its member aggregates. Column order is shared by every
// group read below; an ORDER BY names the alias, never an ordinal, so a
// column added here cannot silently re-sort a listing.
constexpr const char* kGroupColumns =
    "SELECT g.id, g.name, g.project_root, g.tool, g.idempotency_key,"
    " g.launched_by_session_id, g.status, g.output_path, g.retention_class, g.deleted_at,"
    " g.created_at, g.updated_at, g.title, g.title_source, g.plugin_options,"
    " (SELECT COUNT(*) FROM sessions m WHERE m.group_id = g.id AND m.depth = 0),"
    " (SELECT COUNT(*) FROM sessions m WHERE m.group_id = g.id AND m.depth = 0"
    "   AND m.last_failure != ''),"
    " COALESCE((SELECT MAX(m.updated_at) FROM sessions m WHERE m.group_id = g.id),"
    "   g.updated_at) AS last_activity"
    " FROM groups g";

// groups.plugin_options as stored: only ever written as an object's dump, so
// anything else is a damaged row, and reading it as "no options" would
// silently lift a limit a member was meant to run under.
nlohmann::json DecodePluginOptions(const std::string& group_id, const std::string& text) {
    nlohmann::json options = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    const auto plugin_not_object = [&options] {
        return std::any_of(options.begin(), options.end(),
                           [](const nlohmann::json& keys) { return !keys.is_object(); });
    };
    if (!options.is_object() || plugin_not_object()) {
        throw std::runtime_error("group " + group_id + "'s stored plugin options are not a JSON "
                                 "object; the session database is damaged");
    }
    return options;
}

GroupRecord ReadGroupRow(sqlite3_stmt* stmt) {
    const auto text = [stmt](int column) {
        const auto* value = reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
        return value != nullptr ? std::string(value) : std::string();
    };
    GroupRecord group;
    group.group_id = text(0);
    group.name = text(1);
    group.project_root = text(2);
    group.tool = text(3);
    group.idempotency_key = text(4);
    if (sqlite3_column_type(stmt, 5) == SQLITE_TEXT) group.launched_by_session_id = text(5);
    group.status = text(6);
    group.output_path = text(7);
    if (sqlite3_column_type(stmt, 8) == SQLITE_TEXT) group.retention_class = text(8);
    if (sqlite3_column_type(stmt, 9) != SQLITE_NULL) {
        group.deleted_at_unix_ms = sqlite3_column_int64(stmt, 9);
    }
    group.created_at_unix_ms = sqlite3_column_int64(stmt, 10);
    group.updated_at_unix_ms = sqlite3_column_int64(stmt, 11);
    group.title = text(12);
    group.title_source = text(13);
    group.plugin_options = DecodePluginOptions(group.group_id, text(14));
    group.member_count = sqlite3_column_int(stmt, 15);
    group.failed_count = sqlite3_column_int(stmt, 16);
    group.last_activity_unix_ms = sqlite3_column_int64(stmt, 17);
    return group;
}

void BindOptionalText(sqlite3_stmt* stmt, int index, const std::optional<std::string>& value) {
    if (value) {
        sqlite3_bind_text(stmt, index, value->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, index);
    }
}

// Throws unless `id` names a row of `table` -- a clear error instead of an
// FK violation surfacing from the insert.
void RequireRow(sqlite3* db, const char* sql, const std::string& id, const std::string& what) {
    Stmt check(db, sql, "failed to check " + what);
    sqlite3_bind_text(check.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(check.stmt);
    if (rc == SQLITE_ROW) return;
    CheckRowLoopEnd(db, rc, "failed to check " + what);
    throw std::runtime_error(what + " not found: " + id);
}

// Asks for WAL and answers the mode actually in force, lowercase.
// journal_mode answers instead of failing, so a database that could not
// switch (a filesystem without the shared memory WAL needs) stayed in its
// rollback journal silently. It still serves, so it is not refused: the
// caller reports what was lost (see journal_mode()).
std::string SetWalJournal(sqlite3* db) {
    Stmt wal(db, "PRAGMA journal_mode=WAL;", "failed to set journal_mode=WAL");
    const int rc = sqlite3_step(wal.stmt);
    if (rc != SQLITE_ROW) ThrowSqliteError(db, "failed to set journal_mode=WAL");
    std::string mode = ColumnTextOrEmpty(wal.stmt, 0);
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return mode;
}

// Every row's first column, as text.
std::vector<std::string> ReadIds(sqlite3* db, std::string_view sql) {
    Stmt query(db, std::string(sql).c_str(), "failed to look for orphaned rows");
    std::vector<std::string> ids;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        ids.push_back(ColumnTextOrEmpty(query.stmt, 0));
    }
    CheckRowLoopEnd(db, rc, "failed to look for orphaned rows");
    return ids;
}

void DeleteBySession(sqlite3* db, const char* sql, const std::vector<std::string>& session_ids) {
    for (const auto& id : session_ids) {
        Stmt remove(db, sql, "failed to sweep orphaned rows");
        sqlite3_bind_text(remove.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(remove.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db, "failed to sweep orphaned rows");
        }
    }
}

// The ACTIVE transcript's last seq, -1 when it is empty. Caller holds mu_.
std::int64_t ActiveLastSeq(sqlite3* db, std::unordered_map<std::string, sqlite3_stmt*>& cache,
                           const std::string& session_id) {
    // ACTIVE transcript only: a rewound session's HistoryStore must seed its
    // seq accounting from the transcript the user sees, and the next append --
    // which reclaims the discarded tail in its own transaction -- continues
    // that sequence.
    CachedStmt query(db, cache,
                     "SELECT MAX(seq) FROM messages WHERE session_id = ? AND discarded = 0;",
                     "failed to read last message seq");
    sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    // MAX() over any set returns EXACTLY ONE row -- NULL when the set is empty.
    // So `step() != SQLITE_ROW` here is never "no messages": it is a step
    // failure (BUSY/IOERR/CORRUPT) masquerading as -1, which the redo path then
    // read as "empty transcript" and LoadAfter(-1) turned into a FULL transcript
    // load -- duplicated history appended live. A failed read throws.
    if (const int rc = sqlite3_step(query.stmt); rc != SQLITE_ROW) {
        CheckRowLoopEnd(db, rc, "failed to read last message seq");
    }
    if (sqlite3_column_type(query.stmt, 0) == SQLITE_NULL) {
        // MAX() over an empty set is NULL, not 0 -- and 0 is a real seq.
        return -1;
    }
    return sqlite3_column_int64(query.stmt, 0);
}

}  // namespace

const std::vector<Migration>& DefaultMigrations() { return DefaultMigrationsImpl(); }

namespace {

// Whether the file's header marks it a WAL database: the file format
// version bytes are 2 for WAL, 1 for the rollback journal. Read with a plain
// read-only stream, so nothing is created; a short or unreadable file is not.
bool IsWalFile(const std::filesystem::path& path) {
    constexpr std::size_t kFormatVersionOffset = 18;  // NOLINT(readability-magic-numbers): SQLite file format, header offset 18
    constexpr char kWalFormat = 2;  // NOLINT(readability-magic-numbers): SQLite file format, 2 = WAL
    std::ifstream in(path, std::ios::binary);
    char header[kFormatVersionOffset + 2] = {};
    if (!in.read(header, sizeof(header))) return false;
    return header[kFormatVersionOffset] == kWalFormat &&
           header[kFormatVersionOffset + 1] == kWalFormat;
}

// A path as a SQLite URI filename: every byte outside the unreserved set is
// percent-encoded, so a '?', '#' or '%' in the path cannot be read as a query.
std::string UriPath(const std::filesystem::path& path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "file:";
    for (const unsigned char c : path.string()) {
        if (std::isalnum(c) || c == '/' || c == '.' || c == '-' || c == '_' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);  // NOLINT(readability-magic-numbers): a nibble
            out.push_back(kHex[c & 0xF]);  // NOLINT(readability-magic-numbers): a nibble
        }
    }
    return out;
}

}  // namespace

DatabaseProbe ProbeSessionDatabase(const std::filesystem::path& db_path) {
    std::error_code ec;
    // A real open refuses a symlink at the path; so does the probe.
    if (std::filesystem::is_symlink(db_path, ec)) {
        return {"session database '" + db_path.string() +
               "' is a symbolic link; a server refuses to follow it", std::nullopt};
    }
    if (!std::filesystem::exists(db_path, ec)) return {};
    // Read-only and writing nothing. A read-only connection to a WAL database
    // still creates the -wal/-shm files when they are missing; without a WAL
    // holding anything there is nothing to read through (a clean close
    // removes both), so `immutable` opens the main file alone. A live server
    // keeps both files, which mode=ro then reads -- and so is a non-empty
    // -wal with no -shm (a crash's leftover): its frames are the newest
    // content, version included, and `immutable` would skip them. Reading
    // them costs the -shm SQLite builds for it, as a server start would. A database in its rollback journal (one whose
    // filesystem could not take WAL) creates no side files on a read-only
    // open, and is read with locking -- never `immutable`, which would skip
    // the locks a live writer holds and could read a half-written page.
    // (Checked, then opened: a server starting in between can at worst make
    // the probe report a spurious problem.)
    const bool wal_and_shm = std::filesystem::exists(db_path.string() + "-wal", ec) &&
                             std::filesystem::exists(db_path.string() + "-shm", ec);
    const auto wal_size = std::filesystem::file_size(db_path.string() + "-wal", ec);
    const bool live_wal = wal_and_shm || (!ec && wal_size > 0);
    const bool immutable = !live_wal && IsWalFile(db_path);
    const std::string uri = UriPath(db_path) + (immutable ? "?mode=ro&immutable=1" : "?mode=ro");
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                                   nullptr);
    struct Close {
        sqlite3*& db;
        ~Close() { sqlite3_close(db); }
    } close{db};
    if (rc != SQLITE_OK) {
        return {"session database '" + db_path.string() + "': cannot open it read-only: " +
                    (db ? sqlite3_errmsg(db) : "out of memory"),
                std::nullopt};
    }
    // Beside a live server a read can meet its write lock for a moment.
    sqlite3_busy_timeout(db, kBusyTimeoutMs);
    try {
        // The first read is where a file that is not a database fails.
        const int version = ReadUserVersion(db);
        if (version > SessionDatabase::kSchemaVersion) {
            return {"session database '" + db_path.string() +
                        "': " + NewerSchemaError(version, SessionDatabase::kSchemaVersion),
                    std::nullopt};
        }
        // Every table definition parses, or the schema is damaged: preparing
        // any statement that names a table loads the whole schema, and a
        // definition that does not parse fails it ("malformed database
        // schema").
        Stmt schema(db, "SELECT COUNT(*) FROM sqlite_schema;", "failed to read the schema");
        if (sqlite3_step(schema.stmt) != SQLITE_ROW) {
            ThrowSqliteError(db, "failed to read the schema");
        }
        // An older version is only reported: a real start migrates it, and
        // nothing here reads an old schema beyond its version number.
        if (version < SessionDatabase::kSchemaVersion) {
            return {std::nullopt, "session database '" + db_path.string() + "': schema v" +
                                      std::to_string(version) + ", will be migrated to v" +
                                      std::to_string(SessionDatabase::kSchemaVersion) +
                                      " on next start"};
        }
    } catch (const std::exception& e) {
        return {"session database '" + db_path.string() + "': " + e.what(), std::nullopt};
    }
    return {};
}

SessionDatabase::SessionDatabase(const std::filesystem::path& db_path, const OpenOptions& options)
    : path_(db_path) {
    // The directory FIRST: ExclusiveFileLock opens `db_path + ".lock"` below,
    // and open() with O_CREAT still fails ENOENT when a DIRECTORY component
    // is missing (O_CREAT only covers the leaf file) -- a user-configured path
    // with no parent used to die with that misleading error instead of just
    // working. Best-effort: a real failure falls through to the lock open's
    // own error below.
    std::error_code ec;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
    }

    // The single-writer assumption this class is built on, made structural: a
    // second server (or CLI) on the same database is refused at open instead
    // of silently interleaving appends with divergent working sets. Held for
    // the process lifetime; the member order below releases it before the
    // SQLite connection closes.
    lock_ = std::make_unique<store::ExclusiveFileLock>(db_path);

    // This file holds verbatim transcripts and tool output, which routinely
    // carry secrets -- the same material atomic_write's credentials-store
    // convention creates at 0600 -- so it must never be group/other-readable.
    // Create it owner-only ourselves rather than letting sqlite3_open apply
    // the umask (0644&~umask); sqlite3_open then finds the existing inode. A
    // failure here falls through to sqlite3_open's own error handling below
    // rather than masking it. The -wal/-shm sidecars inherit this mode.
    // O_NOFOLLOW: a symlink planted at path_ before this runs must not cause an
    // 0600-owner-only create to land on some other file the caller does not
    // control -- the same reasoning behind ExclusiveFileLock's O_NOFOLLOW. And
    // its refusal is final: falling through, sqlite3_open followed the link
    // and created the target under the umask. A file that already exists with
    // a looser mode (an older binary, a copy) is tightened, and one that
    // cannot be is refused rather than written to. The descriptor stays open
    // across sqlite3_open, so the file SQLite opened can be checked to be
    // this one: a link swapped in between is refused too. (Not
    // SQLITE_OPEN_NOFOLLOW: it refuses a link anywhere in the path, and a
    // data dir under a symlinked parent -- macOS's /var -- is ordinary.)
    const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 && errno == ELOOP) {
        throw std::runtime_error("session database " + path_.string() +
                                 " is a symbolic link; refusing to follow it");
    }
    struct stat ours {};
    if (fd >= 0) {
        const bool tight = ::fchmod(fd, S_IRUSR | S_IWUSR) == 0 ||
                           (::fstat(fd, &ours) == 0 && (ours.st_mode & (S_IRWXG | S_IRWXO)) == 0);
        if (!tight || ::fstat(fd, &ours) != 0) {
            ::close(fd);
            throw std::runtime_error("session database " + path_.string() +
                                     " is readable by others and cannot be made owner-only");
        }
    }

    const int open_rc = sqlite3_open(path_.c_str(), &db_);
    struct stat theirs {};
    const bool swapped = fd >= 0 && open_rc == SQLITE_OK &&
                         (::lstat(path_.c_str(), &theirs) != 0 || S_ISLNK(theirs.st_mode) ||
                          theirs.st_dev != ours.st_dev || theirs.st_ino != ours.st_ino);
    if (fd >= 0) ::close(fd);
    if (open_rc != SQLITE_OK || swapped) {
        const std::string message = swapped ? "the file changed under the open (a symbolic link?)"
                                   : db_    ? sqlite3_errmsg(db_)
                                            : "sqlite3_open failed";
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error("failed to open session database " + path_.string() + ": " + message);
    }

    // WAL: concurrent read-while-write and a crash mid-write leaves the last
    // committed state intact. foreign_keys is OFF by default in SQLite and the
    // cascade deletes depend on it. synchronous=NORMAL is WAL's recommended
    // setting (durability under process crash, not power loss). busy_timeout
    // covers out-of-process readers (`minimal-server --check`'s read-only
    // probe) rather than failing them instantly.
    // wal_autocheckpoint=0: the default (checkpoint every ~1000 WAL pages)
    // landed checkpoint I/O inside a committing append -- under mu_, on the
    // tool-result path -- instead of on the reaper's tick (see
    // MaybeRunPassiveCheckpoint).
    //
    // Everything from here can throw after sqlite3_open succeeded, and a
    // constructor that exits via exception never runs the destructor (the
    // object was never fully constructed) -- so without this try/catch the
    // sqlite handle (fd + memory) and the -wal/-shm sidecars would leak. Close
    // and rethrow.
    try {
        // Before the journal switch: it takes the file's exclusive lock, and a
        // reader holding a lock for a moment must cost a wait, not the open.
        sqlite3_busy_timeout(db_, kBusyTimeoutMs);
        journal_mode_ = SetWalJournal(db_);
        // NORMAL is safe only under WAL; the rollback journal must be synced
        // before pages are written, or power loss can corrupt the file.
        ExecChecked(db_,
                    journal_mode_ == "wal" ? "PRAGMA synchronous=NORMAL;" : "PRAGMA synchronous=FULL;",
                    "failed to set synchronous");
        for (const char* pragma : {"PRAGMA foreign_keys=ON;", "PRAGMA wal_autocheckpoint=0;"}) {
            ExecChecked(db_, pragma, std::string("failed to set ") + pragma);
        }

        const auto& migrations = options.migrations ? *options.migrations : DefaultMigrations();
        ApplyMigrations(db_, kSchemaVersion, migrations);

        // Orphan sweep: message or checkpoint rows whose session is gone. This
        // binary deletes messages BEFORE the session row (see DeleteSession), so a
        // crash mid-delete leaves a session with a partial transcript, not
        // orphans -- the sweep exists for databases written by paths that cannot
        // make that promise (one written while foreign_keys was off, or by a
        // crashed older binary).
        //
        // It runs before listen on every start, so it must not cost a scan of
        // the transcript: the FIND walks the DISTINCT session ids through the
        // (session_id, ...) index -- one seek per session, not one probe per
        // message -- as a plain read, and only a database that has orphans
        // takes the write lock to delete them, by indexed session id.
        //
        // Best-effort by design: a failure (a corrupt page in the messages table,
        // a busy disk) is rolled back and swallowed, because the sweep is hygiene
        // rather than correctness -- refusing to open over it would make a
        // corrupt-but-servable database unstartable, and the corruption surfaces
        // at read time anyway.
        try {
            const auto orphaned_messages = ReadIds(db_, kOrphanedMessageSessionsSql);
            const auto orphaned_compactions = ReadIds(db_, kOrphanedCompactionSessionsSql);
            if (!orphaned_messages.empty() || !orphaned_compactions.empty()) {
                ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin orphan sweep");
                DeleteBySession(db_, "DELETE FROM messages WHERE session_id = ?1;",
                                orphaned_messages);
                DeleteBySession(db_, "DELETE FROM compactions WHERE session_id = ?1;",
                                orphaned_compactions);
                ExecChecked(db_, "COMMIT;", "failed to commit orphan sweep");
            }
        } catch (...) {
            store::BestEffortRollback(db_);
        }
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

SessionDatabase::~SessionDatabase() {
    if (db_) {
        // Cached statements must die before their connection.
        for (auto& [sql, stmt] : prepared_) {
            sqlite3_finalize(stmt);
        }
        prepared_.clear();
        // A clean close of the last connection checkpoints the WAL and removes
        // the -wal/-shm side files, leaving one self-contained database file.
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

std::int64_t SessionDatabase::NextTimestamp() {
    const std::int64_t now = NowMillis();
    last_ts_ = (now > last_ts_) ? now : last_ts_ + 1;
    return last_ts_;
}

SessionSummary SessionDatabase::CreateSession(std::string name, std::string project_root,
                                              std::string agent_preset,
                                              std::optional<std::string> model,
                                              const SessionLinks& links) {
    std::lock_guard lock(mu_);
    const std::int64_t now = NextTimestamp();

    // Clear errors here instead of an FK violation surfacing from the insert.
    if (links.launched_by_session_id) {
        RequireRow(db_, "SELECT 1 FROM sessions WHERE id = ?;", *links.launched_by_session_id,
                   "launching session");
    }
    // A child joins its launcher's unit: the unit's root (the launcher, when
    // it tops one), one level deeper, and the root's retention class -- read
    // under the same lock as the insert, so a concurrent class edit lands on
    // either side of it whole.
    std::optional<std::string> root_session_id;
    int depth = 0;
    std::optional<std::string> retention_class = links.retention_class;
    std::string retention_source = links.retention_source;
    if (links.child) {
        if (!links.launched_by_session_id) {
            throw std::invalid_argument("a child session needs the session that launched it");
        }
        Stmt launcher(db_,
                      "SELECT COALESCE(l.root_session_id, l.id), l.depth, r.retention_class"
                      " FROM sessions l JOIN sessions r ON r.id = COALESCE(l.root_session_id, l.id)"
                      " WHERE l.id = ?;",
                      "failed to read the launching session");
        sqlite3_bind_text(launcher.stmt, 1, links.launched_by_session_id->c_str(), -1,
                          SQLITE_TRANSIENT);
        const int rc = sqlite3_step(launcher.stmt);
        if (rc != SQLITE_ROW) {
            CheckRowLoopEnd(db_, rc, "failed to read the launching session");
            throw std::runtime_error("unknown launching session: " +
                                     *links.launched_by_session_id);
        }
        root_session_id = ColumnTextOrEmpty(launcher.stmt, 0);
        depth = sqlite3_column_int(launcher.stmt, 1) + 1;
        retention_class.reset();
        if (sqlite3_column_type(launcher.stmt, 2) == SQLITE_TEXT) {
            retention_class = ColumnTextOrEmpty(launcher.stmt, 2);
        }
        retention_source = "inherited";
    }
    // The group's fields for the summary, read with the check that it is
    // there: read after the INSERT, a failed step left a created session
    // reported with no group.
    std::string group_name, group_project_root, group_title;
    if (links.group_id) {
        // Under mu_, like MarkGroupDeleted: a group's deletion and a member
        // joining cannot interleave.
        Stmt group(db_,
                   "SELECT name, project_root, title FROM groups"
                   " WHERE id = ? AND deleted_at IS NULL;",
                   "failed to check group");
        sqlite3_bind_text(group.stmt, 1, links.group_id->c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(group.stmt);
        if (rc != SQLITE_ROW) {
            CheckRowLoopEnd(db_, rc, "failed to check group");
            throw std::runtime_error("group not found: " + *links.group_id);
        }
        group_name = ColumnTextOrEmpty(group.stmt, 0);
        group_project_root = ColumnTextOrEmpty(group.stmt, 1);
        group_title = ColumnTextOrEmpty(group.stmt, 2);
    }

    const std::string id = GenerateUlid();
    // An explicitly named session is recorded as such (see IsExplicitlyNamed);
    // the auto-naming rule and the rename seam both honor it later.
    const char* name_source = name.empty() ? "" : "explicit";
    Stmt insert(
        db_,
        "INSERT INTO sessions (id, root_session_id, name, name_source, project_root,"
        " agent_preset, created_at, updated_at, model, origin, retention_class,"
        " retention_source, launched_by_session_id, group_id, depth, system_prefix_prompt)"
        " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
        "failed to create session");
    sqlite3_bind_text(insert.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
    BindOptionalText(insert.stmt, 2, root_session_id);
    sqlite3_bind_text(insert.stmt, 3, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insert.stmt, 4, name_source, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insert.stmt, 5, project_root.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(insert.stmt, 6, agent_preset.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert.stmt, 7, now);
    sqlite3_bind_int64(insert.stmt, 8, now);
    BindOptionalText(insert.stmt, 9, model);
    sqlite3_bind_text(insert.stmt, 10, links.origin.c_str(), -1, SQLITE_TRANSIENT);
    BindOptionalText(insert.stmt, 11, retention_class);
    sqlite3_bind_text(insert.stmt, 12, retention_source.c_str(), -1, SQLITE_TRANSIENT);
    BindOptionalText(insert.stmt, 13, links.launched_by_session_id);
    BindOptionalText(insert.stmt, 14, links.group_id);
    sqlite3_bind_int(insert.stmt, 15, depth);
    sqlite3_bind_text(insert.stmt, 16, links.system_prefix_prompt.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(insert.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to create session");
    }

    SessionSummary summary;
    summary.session_id = id;
    summary.root_session_id = std::move(root_session_id);
    summary.depth = depth;
    summary.name = std::move(name);
    summary.name_source = name_source;
    summary.project_root = std::move(project_root);
    summary.agent_preset = std::move(agent_preset);
    summary.created_at_unix_ms = now;
    summary.updated_at_unix_ms = now;
    summary.model = std::move(model);
    summary.launched_by_session_id = links.launched_by_session_id;
    summary.group_id = links.group_id;
    summary.origin = links.origin;
    summary.system_prefix_prompt = links.system_prefix_prompt;
    summary.retention_class = std::move(retention_class);
    summary.retention_source = std::move(retention_source);
    summary.group_name = std::move(group_name);
    summary.group_project_root = std::move(group_project_root);
    summary.group_title = std::move(group_title);
    return summary;
}

std::int64_t SessionDatabase::AppendMessage(const std::string& session_id,
                                            const llm::Message& message, int token_count,
                                            const MessageAttribution& attribution) {
    const AppendEntry entry{&message, token_count, attribution};
    return AppendMessages(session_id, std::span<const AppendEntry>(&entry, 1));
}

std::int64_t SessionDatabase::AppendMessages(const std::string& session_id,
                                             std::span<const AppendEntry> entries) {
    if (entries.empty()) throw std::logic_error("AppendMessages: no entries");
    // Encode OUTSIDE the mutex. mu_ is the one lock every session's appends and
    // reads serialize on, and the JSON encode -- the DOM plus the dump -- is the
    // expensive half of an append. Holding the lock through it stalled every
    // other session behind one session's tool result for the whole encode.
    // The transaction itself (and NextTimestamp, which mutates last_ts_) still
    // runs under the lock; only pure computation over the caller's message is
    // hoisted.
    //
    // REPLACE, not the default strict handler. dump() throws type_error.316 on
    // invalid UTF-8, and nothing between a child process's raw stdout and this
    // line validates encoding -- one `cat` of a binary file, or a tool printing
    // Latin-1, threw here. That throw arrived BEFORE the transaction, so the
    // message was persisted nowhere and AgentLoop::AppendAndPersist never
    // reached its history_.push_back either: the assistant's tool_use was
    // already in history, its results were not, and every later turn 400'd on
    // the orphaned call. Substituting U+FFFD keeps a byte of noise from
    // destroying a conversation; the transcript is a record of what was said,
    // not a binary-faithful channel.
    std::vector<std::string> content_jsons;
    content_jsons.reserve(entries.size());
    for (const AppendEntry& entry : entries) {
        content_jsons.push_back(MessageToJson(*entry.message)
                                    .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    }

    std::lock_guard lock(mu_);

    std::int64_t assigned_seq = 0;
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin append");
    try {
        // THE FORK, and it must be the transaction's first statement. The first
        // append after a rewind permanently discards the marked tail: doing it
        // here makes the branch discard atomic with the append that replaces
        // it (a crash before this transaction keeps redo alive; a crash after
        // it leaves the fork standing), and it guarantees the MAX(seq)
        // subquery below reads the ACTIVE transcript -- the new append
        // continues the sequence the user sees rather than landing above rows
        // they rewound away.
        CachedStmt reclaim(db_, prepared_,
                           "DELETE FROM messages WHERE session_id = ? AND discarded = 1;",
                           "failed to reclaim discarded messages");
        sqlite3_bind_text(reclaim.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(reclaim.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to reclaim discarded messages");
        }
        // Compactions that ran on the discarded branch go with it: their
        // at_seq positions are about to be reused by the new branch's seqs.
        CachedStmt reclaim_compactions(
            db_, prepared_,
            "DELETE FROM compactions WHERE session_id = ?1 AND at_seq >"
            " COALESCE((SELECT MAX(seq) FROM messages WHERE session_id = ?1), -1);",
            "failed to reclaim discarded compactions");
        sqlite3_bind_text(reclaim_compactions.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(reclaim_compactions.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to reclaim discarded compactions");
        }

        // ALL entries land in this one transaction: a tool round's assistant
        // message and its results commit together or not at all, so no reader
        // or resume ever sees a tool_use without its results.
        for (std::size_t i = 0; i < entries.size(); ++i) {
        const AppendEntry& entry = entries[i];
        const std::string& content_json = content_jsons[i];
        const char* role = entry.message->role == llm::Role::User ? "user" : "assistant";
        const MessageAttribution& attribution = entry.attribution;
        const int token_count = entry.token_count;
        const std::int64_t now = NextTimestamp();
        // A purge running on this session must be able to tell this message
        // from the ones its snapshot saw (see DeleteTranscriptsChunked).
        std::int64_t created_at = now;
        if (const auto floor = purge_stamp_floors_.find(session_id);
            floor != purge_stamp_floors_.end()) {
            created_at = std::max(now, floor->second.at + 1);
            floor->second.at = created_at;
        }
        // Validate the session and touch last-activity first: appending to a
        // session that does not exist is a wiring bug and must be loud, not a
        // silently dropped row. The message_count bump rides the same
        // statement -- and the same transaction, so the maintained count the
        // picker reads is exact even across a crash mid-append.
        CachedStmt touch(db_, prepared_,
                         "UPDATE sessions SET updated_at = ?, message_count = message_count + 1"
                         " WHERE id = ?;",
                         "failed to touch session");
        sqlite3_bind_int64(touch.stmt, 1, now);
        sqlite3_bind_text(touch.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
        // The two conditions are SEPARATE because they are different problems.
        // Folding them reported a full disk, a locked database or an I/O error
        // as "unknown session" -- and the comment above says this message is
        // meant to be loud about a WIRING BUG, so it sent the next reader
        // hunting one that was not there.
        if (const int rc = sqlite3_step(touch.stmt); rc != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to touch session " + session_id);
        }
        if (sqlite3_changes(db_) == 0) {
            throw std::runtime_error("cannot append to unknown session: " + session_id);
        }

        // seq is the next per-session value over the ACTIVE transcript. The
        // discarded=0 filter is defense in depth -- the reclaim above should
        // have removed every marked row -- because a collision here would
        // otherwise be a silent seq gap the contiguous-suffix invariant
        // cannot describe. The UNIQUE(session_id, seq) constraint is the
        // backstop if this arithmetic is ever wrong either way.
        CachedStmt insert(
            db_, prepared_,
            "INSERT INTO messages (session_id, seq, role, content_json, token_count, created_at,"
            " agent_preset, model, sent_by)"
            " VALUES (?, COALESCE((SELECT MAX(seq) FROM messages"
            " WHERE session_id = ? AND discarded = 0), -1) + 1,"
            " ?, ?, ?, ?, ?, ?, ?);",
            "failed to append message");
        sqlite3_bind_text(insert.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 3, role, -1, SQLITE_STATIC);
        // STATIC with an explicit length, not TRANSIENT with a strlen. content_json
    // is the largest thing on this path -- a tool result can be hundreds of KB --
    // and TRANSIENT tells SQLite to malloc and memcpy the whole thing, a third
    // full copy after the JSON DOM and the dump(). It outlives the step() below,
    // and ~CachedStmt clears bindings, so nothing retains the pointer.
    sqlite3_bind_text(insert.stmt, 4, content_json.data(),
                      static_cast<int>(content_json.size()), SQLITE_STATIC);
        sqlite3_bind_int(insert.stmt, 5, token_count);
        sqlite3_bind_int64(insert.stmt, 6, created_at);
        BindTextOrNull(insert.stmt, 7, attribution.agent_preset);
        BindTextOrNull(insert.stmt, 8, attribution.model);
        BindTextOrNull(insert.stmt, 9, attribution.sent_by);
        if (sqlite3_step(insert.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to append message");
        }

        // Still inside the transaction, so this reads the row just written and
        // cannot see another writer's -- and there is only one writer anyway.
        CachedStmt read_seq(db_, prepared_, "SELECT seq FROM messages WHERE id = ?;",
                            "failed to read back seq");
        sqlite3_bind_int64(read_seq.stmt, 1, sqlite3_last_insert_rowid(db_));
        if (sqlite3_step(read_seq.stmt) != SQLITE_ROW) {
            ThrowSqliteError(db_, "failed to read back seq");
        }
        assigned_seq = sqlite3_column_int64(read_seq.stmt, 0);
        }

        ExecChecked(db_, "COMMIT;", "failed to commit append");
    } catch (...) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err) != SQLITE_OK && err) {
            sqlite3_free(err);
        }
        throw;
    }
    // The reaper's threshold, not the transaction's: a committed append counts
    // even though the counter is checked without mu_ (see the member comment).
    appends_since_checkpoint_.fetch_add(static_cast<int>(entries.size()),
                                        std::memory_order_release);
    return assigned_seq;
}

SessionDatabase::CheckpointOutcome SessionDatabase::MaybeRunPassiveCheckpoint() {
    // No WAL, nothing to checkpoint (the rollback journal writes in place).
    if (journal_mode_ != "wal" ||
        appends_since_checkpoint_.load(std::memory_order_acquire) < kCheckpointAppends) {
        return CheckpointOutcome::kNotDue;
    }
    // Claim the accumulated appends BEFORE deciding the checkpoint is due, so
    // appends landing during the checkpoint are counted toward the next one.
    // (A failed attempt below therefore also waits for kCheckpointAppends more
    // appends before retrying -- that throttle is deliberate: retrying every
    // reaper tick would hold mu_ behind a busy-timeout-bounded RESTART each
    // time. The failure is surfaced through checkpoint_failures() instead.)
    // The reset cannot lose an append: the counter is bumped under mu_ after
    // the append's COMMIT, so one zeroed here committed before the checkpoint
    // below (which takes mu_) and is in it.
    appends_since_checkpoint_.store(0, std::memory_order_relaxed);
    std::lock_guard lock(mu_);
    // RESTART, not PASSIVE -- a measured correction to the plan's wording.
    // PASSIVE backfills frames into the main database but NEVER resets the
    // log, so with autocheckpoint disabled the WAL would grow without bound
    // (verified: 1043 frames backfilled, a fresh reader still saw all 1043).
    // RESTART backfills the same frames and then ensures the next writer
    // restarts from the head of the log. The blocking RESTART accepts is only
    // against out-of-process readers -- in-process there is exactly one
    // connection and the reaper already holds mu_ -- and it is bounded by
    // busy_timeout (5 s), rare (`--check`'s read-only probe), and
    // amortized: once per kCheckpointAppends appends instead of inside every
    // committing append. A busy result loses nothing; the frames remain and
    // a later attempt picks them up. Failures are deliberately not thrown:
    // the reaper is the caller, and a failed best-effort optimization must not
    // take the tick down -- but they are counted and returned, so the wiring
    // can make a persistently pinned WAL visible instead of swallowing it.
    const int rc = sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_RESTART, nullptr, nullptr);
    if (rc == SQLITE_OK) {
        checkpoint_failures_.store(0, std::memory_order_relaxed);
        return CheckpointOutcome::kCompleted;
    }
    checkpoint_failures_.fetch_add(1, std::memory_order_relaxed);
    return CheckpointOutcome::kFailed;
}

int SessionDatabase::wal_autocheckpoint() const {
    std::lock_guard lock(mu_);
    // There is no C getter (sqlite3_wal_autocheckpoint is setter-only), so the
    // pragma reports the connection's own current value.
    Stmt query(db_, "PRAGMA wal_autocheckpoint;", "failed to read wal_autocheckpoint");
    if (sqlite3_step(query.stmt) != SQLITE_ROW) {
        ThrowSqliteError(db_, "failed to read wal_autocheckpoint");
    }
    return sqlite3_column_int(query.stmt, 0);
}

bool SessionDatabase::SetDefaultName(const std::string& session_id, const std::string& name) {
    std::lock_guard lock(mu_);
    // Only when the session still has no name: an explicit creation name or a
    // name an observer plugin set later is never clobbered. The source is
    // recorded with it (migration v6), so the rename seam can tell a
    // generated title from a default apart from a user's choice.
    CachedStmt rename(db_, prepared_,
                      "UPDATE sessions SET name = ?, name_source = 'default'"
                      " WHERE id = ? AND name = '';",
                      "failed to set default session name");
    sqlite3_bind_text(rename.stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(rename.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(rename.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to set default session name");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::UpdateSessionName(const std::string& session_id, const std::string& name,
                                        std::string_view name_source) {
    std::lock_guard lock(mu_);
    Stmt update(db_, "UPDATE sessions SET name = ?, name_source = ?, updated_at = ?"
                     " WHERE id = ?;",
               "failed to rename session");
    sqlite3_bind_text(update.stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, name_source.data(),
                      static_cast<int>(name_source.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(update.stmt, 3, NextTimestamp());
    sqlite3_bind_text(update.stmt, 4, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to rename session");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::UpdateSessionNameUnlessExplicit(const std::string& session_id,
                                                      const std::string& name,
                                                      std::string_view name_source) {
    std::lock_guard lock(mu_);
    Stmt update(db_,
               "UPDATE sessions SET name = ?, name_source = ?, updated_at = ?"
               " WHERE id = ? AND name_source != 'explicit';",
               "failed to rename session");
    sqlite3_bind_text(update.stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, name_source.data(),
                      static_cast<int>(name_source.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(update.stmt, 3, NextTimestamp());
    sqlite3_bind_text(update.stmt, 4, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to rename session");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::UpdateSessionModel(const std::string& session_id,
                                         const std::optional<std::string>& model) {
    std::lock_guard lock(mu_);
    // No updated_at touch: a model switch is not transcript activity, and
    // updated_at is the picker's sort key -- /model must not reorder the list.
    Stmt update(db_, "UPDATE sessions SET model = ? WHERE id = ?;",
                "failed to update session model");
    if (model) {
        sqlite3_bind_text(update.stmt, 1, model->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(update.stmt, 1);
    }
    sqlite3_bind_text(update.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to update session model");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::UpdateSessionAgentPreset(const std::string& session_id,
                                               const std::string& agent_preset) {
    std::lock_guard lock(mu_);
    // No updated_at touch, same reasoning as UpdateSessionModel.
    Stmt update(db_, "UPDATE sessions SET agent_preset = ? WHERE id = ?;",
                "failed to update session agent preset");
    sqlite3_bind_text(update.stmt, 1, agent_preset.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to update session agent preset");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::IsExplicitlyNamed(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    CachedStmt query(db_, prepared_,
                     "SELECT 1 FROM sessions WHERE id = ? AND name_source = 'explicit';",
                     "failed to check session name source");
    sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(query.stmt);
    if (rc == SQLITE_ROW) return true;
    // A lock or I/O failure is not "not explicitly named" -- same ruling as
    // SessionExists.
    CheckRowLoopEnd(db_, rc, "failed to check session name source");
    return false;
}

namespace {

// The session and every child session under it -- launch links whose run
// joined its launcher's unit (root_session_id set) -- and with
// `include_launched` every launched run as well. Must be called with mu_
// held. UNION, not UNION ALL: the CTE must never revisit a row.
std::vector<std::string> CollectSubtree(sqlite3* db, const std::string& session_id,
                                        bool include_launched) {
    std::vector<std::string> ids;
    Stmt collect(db,
                 "WITH RECURSIVE tree(id) AS ("
                 "  SELECT id FROM sessions WHERE id = ?1"
                 "  UNION"
                 "  SELECT s.id FROM sessions s JOIN tree t ON s.launched_by_session_id = t.id"
                 "     AND (?2 OR s.root_session_id IS NOT NULL)"
                 ") SELECT id FROM tree;",
                 "failed to collect a session subtree");
    sqlite3_bind_text(collect.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(collect.stmt, 2, include_launched ? 1 : 0);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(collect.stmt)) == SQLITE_ROW) {
        ids.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(collect.stmt, 0)));
    }
    CheckRowLoopEnd(db, rc, "failed to collect a session subtree");
    return ids;
}

// Every message of each session, in chunked sub-transactions (see
// DeleteSessions). message_count is decremented by the active rows inside
// each chunk's transaction, so a partial state keeps the count consistent
// with the rows that survive. Called WITHOUT mu_: it takes the lock for one chunk at a time,
// so other sessions' appends and reads interleave with a long delete instead
// of waiting for all of it -- held across the whole loop, the chunking bought
// nothing in-process.
//
// `only_existing`: only the messages there when the call began. Between
// chunks the lock is free, so a session resumed meanwhile can append; a purge
// (the session stays) must not delete that append it never saw. A delete of
// the whole session takes everything -- the row goes with it anyway.
//
// "There when the call began" cannot be an id alone: messages.id is a plain
// rowid, reused once the table's highest rows are gone -- and a purge
// deleting the newest messages is exactly what frees them, so an append in
// the gap after a chunk can take an id at or under the snapshot's. The
// boundary is therefore also a creation stamp: `floor_at` (called under mu_)
// tells the caller the newest stamp the session holds, and every append to
// the session while the purge runs stamps its messages strictly past it. A
// row is purged only when it is under both. The loop also stops once it has
// taken as many rows as the snapshot counted, rather than running one more
// chunk after an exactly full one.
void DeleteTranscriptsChunked(
    sqlite3* db, std::mutex& mu, const std::vector<std::string>& ids, bool only_existing,
    const std::function<void(const std::string&, std::int64_t)>& floor_at) {
    for (const auto& id : ids) {
        std::int64_t ceiling = std::numeric_limits<std::int64_t>::max();
        std::int64_t stamped_by = std::numeric_limits<std::int64_t>::max();
        std::size_t expected = std::numeric_limits<std::size_t>::max();
        if (only_existing) {
            std::lock_guard lock(mu);
            Stmt last(db,
                      "SELECT COALESCE(MAX(id), 0), COUNT(*), COALESCE(MAX(created_at), 0)"
                      " FROM messages WHERE session_id = ?1;",
                      "failed to read the last message");
            sqlite3_bind_text(last.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(last.stmt) != SQLITE_ROW) {
                ThrowSqliteError(db, "failed to read the last message");
            }
            ceiling = static_cast<std::int64_t>(sqlite3_column_int64(last.stmt, 0));
            expected = static_cast<std::size_t>(sqlite3_column_int64(last.stmt, 1));
            // A stamp from an earlier process whose clock ran ahead is still
            // under the boundary: this session's appends move past it.
            stamped_by = static_cast<std::int64_t>(sqlite3_column_int64(last.stmt, 2));
            floor_at(id, stamped_by);
        }
        std::size_t total = 0;
        std::size_t removed = 0;
        do {
            std::lock_guard lock(mu);
            Stmt chunk(db, "DELETE FROM messages WHERE id IN"
                           " (SELECT id FROM messages WHERE session_id = ?1 AND id <= ?3"
                           "  AND created_at <= ?4 LIMIT ?2)"
                           " RETURNING discarded;",
                       "failed to delete message chunk");
            Stmt count(db, "UPDATE sessions SET message_count = MAX(0, message_count - ?1)"
                           " WHERE id = ?2;",
                       "failed to update session message_count for delete chunk");
            ExecChecked(db, "BEGIN IMMEDIATE;", "failed to begin delete chunk");
            sqlite3_bind_text(chunk.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(chunk.stmt, 2, kRowsPerLockedChunk);
            sqlite3_bind_int64(chunk.stmt, 3, ceiling);
            sqlite3_bind_int64(chunk.stmt, 4, stamped_by);
            // message_count counts the ACTIVE transcript, so only the active
            // rows a chunk takes come off it: a rewound (discarded) tail is
            // deleted too, and counting it would zero the count while active
            // rows remain for the next chunk.
            removed = 0;
            std::size_t removed_active = 0;
            int rc = sqlite3_step(chunk.stmt);
            for (; rc == SQLITE_ROW; rc = sqlite3_step(chunk.stmt)) {
                ++removed;
                if (sqlite3_column_int(chunk.stmt, 0) == 0) ++removed_active;
            }
            if (rc != SQLITE_DONE) {
                // Capture the original error BEFORE rolling back: a failed
                // rollback overwrites sqlite3_errmsg and would mask the
                // real cause behind a rollback message.
                const std::string original = sqlite3_errmsg(db);
                BestEffortRollback(db);
                throw std::runtime_error("failed to delete message chunk: " + original);
            }
            if (removed_active > 0) {
                sqlite3_bind_int64(count.stmt, 1, static_cast<sqlite3_int64>(removed_active));
                sqlite3_bind_text(count.stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(count.stmt) != SQLITE_DONE) {
                    const std::string original = sqlite3_errmsg(db);
                    BestEffortRollback(db);
                    throw std::runtime_error(
                        "failed to update session message_count for delete chunk: " + original);
                }
            }
            // A failed COMMIT leaves the transaction OPEN on the one shared
            // connection: every later BEGIN IMMEDIATE -- every append of every
            // session -- would then fail with "cannot start a transaction
            // within a transaction" for the rest of the process. Roll back
            // like the step failures above do.
            try {
                ExecChecked(db, "COMMIT;", "failed to commit delete chunk");
            } catch (...) {
                BestEffortRollback(db);
                throw;
            }
            total += removed;
        } while (removed == static_cast<std::size_t>(kRowsPerLockedChunk) && total < expected);
    }
}

}  // namespace

std::vector<std::string> SessionDatabase::SubtreeIds(const std::string& session_id,
                                                     bool include_launched) const {
    std::lock_guard lock(mu_);
    return CollectSubtree(db_, session_id, include_launched);
}

std::vector<std::string> SessionDatabase::LauncherChain(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    // Launch links never form a cycle (a launcher exists before its run), but
    // the walk is bounded all the same: a damaged row must not spin it.
    Stmt walk(db_,
              "WITH RECURSIVE up(id, hops) AS ("
              "  SELECT launched_by_session_id, 1 FROM sessions"
              "   WHERE id = ?1 AND launched_by_session_id IS NOT NULL"
              "  UNION ALL"
              "  SELECT s.launched_by_session_id, up.hops + 1 FROM sessions s JOIN up ON s.id = up.id"
              "   WHERE s.launched_by_session_id IS NOT NULL AND up.hops < ?2"
              ") SELECT id FROM up ORDER BY hops;",
              "failed to walk the launch chain");
    sqlite3_bind_text(walk.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(walk.stmt, 2, kMaxLaunchChainHops);
    std::vector<std::string> chain;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(walk.stmt)) == SQLITE_ROW) chain.push_back(ColumnTextOrEmpty(walk.stmt, 0));
    CheckRowLoopEnd(db_, rc, "failed to walk the launch chain");
    return chain;
}

bool SessionDatabase::DeleteSession(const std::string& session_id, bool include_launched) {
    std::vector<std::string> doomed;
    {
        // The doomed set: the session and every descendant (the self-FK
        // cascade used to reach children implicitly; the explicit set must,
        // too), and with include_launched the runs it launched.
        std::lock_guard lock(mu_);
        doomed = CollectSubtree(db_, session_id, include_launched);
    }
    if (doomed.empty()) return false;
    return DeleteSessions(doomed) > 0;
}

std::size_t SessionDatabase::DeleteSessions(const std::vector<std::string>& session_ids) {
    if (session_ids.empty()) return 0;

    // Chunked deletes, one sub-transaction (and one hold of mu_) per chunk --
    // NOT one transaction around the whole delete. The old single-statement
    // cascade held mu_ while it walked and removed the ENTIRE transcript: for
    // a 100k-message session that is every other session's appends and reads
    // stalled behind one DELETE, minutes on slow storage. Chunks cost the same
    // total work but interleave, so the stall per other-session operation
    // drops from whole-transcript to one chunk. The tradeoff, deliberate: a
    // crash mid-delete leaves the session row (and a PARTIAL transcript)
    // behind rather than all-or-nothing -- the operator deletes again, and the
    // startup orphan sweep cleans what a crash can orphan.
    DeleteTranscriptsChunked(db_, mu_, session_ids, /*only_existing=*/false,
                             [](const std::string&, std::int64_t) {});
    std::lock_guard lock(mu_);

    // The rows themselves: compaction checkpoints ride the FK cascade, and the
    // (now message-less) session rows go in one statement -- a full-transcript
    // cascade no longer happens inside it, because there is nothing left to
    // cascade but the rows.
    std::size_t deleted = 0;
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin session delete");
    try {
        // Counted before any delete: a pre-v17 row's parent cascade could
        // remove a listed row with another, and sqlite3_changes() does not
        // count rows a cascade took.
        for (const auto& id : session_ids) {
            Stmt exists(db_, "SELECT 1 FROM sessions WHERE id = ?;", "failed to check session");
            sqlite3_bind_text(exists.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(exists.stmt);
            if (rc == SQLITE_ROW) {
                ++deleted;
            } else {
                CheckRowLoopEnd(db_, rc, "failed to check session");
            }
        }
        for (const auto& id : session_ids) {
            Stmt del(db_, "DELETE FROM sessions WHERE id = ?;", "failed to delete session");
            sqlite3_bind_text(del.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(del.stmt) != SQLITE_DONE) {
                ThrowSqliteError(db_, "failed to delete session");
            }
        }
        // A child session whose launcher went without it (a caller deleting
        // rows by hand, a run record removed on its own) was unlinked by the
        // foreign keys; it now tops a unit of its own, and what it launched
        // sits under it. Recomputed from the unlinked rows down, in the
        // same transaction, so no reader sees a child (depth > 0) with no
        // launcher or a unit with no top.
        ExecChecked(db_,
                    "WITH RECURSIVE moved(id, root, depth) AS ("
                    "  SELECT id, NULL, 0 FROM sessions"
                    "   WHERE depth > 0 AND launched_by_session_id IS NULL"
                    "  UNION ALL"
                    "  SELECT s.id, COALESCE(m.root, m.id), m.depth + 1 FROM sessions s"
                    "   JOIN moved m ON s.launched_by_session_id = m.id WHERE s.depth > 0"
                    ") UPDATE sessions SET root_session_id = moved.root, depth = moved.depth"
                    " FROM moved WHERE moved.id = sessions.id;",
                    "failed to re-root the runs a delete left behind");
        ExecChecked(db_, "COMMIT;", "failed to commit session delete");
    } catch (...) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err) != SQLITE_OK && err) {
            sqlite3_free(err);
        }
        throw;
    }
    return deleted;
}

bool SessionDatabase::SetRetention(const std::string& session_id,
                                   const std::string& retention_class, std::string_view source) {
    std::lock_guard lock(mu_);
    // No updated_at touch: a class change is not activity, and the TTL counts
    // from the last activity -- re-arming it on every edit would let a
    // retention change postpone the very expiry it was meant to set.
    Stmt update(db_, "UPDATE sessions SET retention_class = ?, retention_source = ?"
                     " WHERE id = ? AND pruned_at IS NULL;",
                "failed to set session retention");
    sqlite3_bind_text(update.stmt, 1, retention_class.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, source.data(), static_cast<int>(source.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 3, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to set session retention");
    }
    return sqlite3_changes(db_) == 1;
}

void SessionDatabase::RecordOutcome(const std::string& session_id, std::string_view stop_reason,
                                    std::string_view failure, std::string_view result_json,
                                    std::optional<PauseState> pause_state) {
    // A result past the cap is not truncated into invalid JSON: the record
    // keeps none, and the stop reason still says the turn ended with one.
    const std::string_view kept =
        result_json.size() <= static_cast<std::size_t>(kRunRecordResultCapBytes)
            ? result_json
            : std::string_view();
    std::lock_guard lock(mu_);
    CachedStmt update(db_, prepared_,
                      "UPDATE sessions SET last_stop_reason = ?, last_failure = ?,"
                      " last_result_json = ?, turn_count = turn_count + 1,"
                      " pause_state = COALESCE(?, pause_state) WHERE id = ?;",
                      "failed to record the turn outcome");
    sqlite3_bind_text(update.stmt, 1, stop_reason.empty() ? "" : stop_reason.data(),
                      static_cast<int>(stop_reason.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, failure.empty() ? "" : failure.data(),
                      static_cast<int>(failure.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 3, kept.empty() ? "" : kept.data(),
                      static_cast<int>(kept.size()), SQLITE_TRANSIENT);
    if (pause_state) {
        sqlite3_bind_int(update.stmt, 4, static_cast<int>(*pause_state));
    } else {
        sqlite3_bind_null(update.stmt, 4);
    }
    sqlite3_bind_text(update.stmt, 5, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to record the turn outcome");
    }
}

bool SessionDatabase::UpdatePauseState(const std::string& session_id, PauseState pause_state) {
    std::lock_guard lock(mu_);
    // No updated_at touch: a pause is not transcript activity, and the
    // picker must not reorder on it (UpdateSessionModel's reasoning).
    CachedStmt update(db_, prepared_, "UPDATE sessions SET pause_state = ? WHERE id = ?;",
                      "failed to store the pause state");
    sqlite3_bind_int(update.stmt, 1, static_cast<int>(pause_state));
    sqlite3_bind_text(update.stmt, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to store the pause state");
    }
    return sqlite3_changes(db_) == 1;
}

std::vector<RetentionCandidate> SessionDatabase::ListRetentionCandidates(
    bool include_keep,
    const std::optional<std::map<std::string, std::int64_t>>& due_before) const {
    std::string due_json;
    if (due_before) due_json = nlohmann::json(*due_before).dump();
    std::lock_guard lock(mu_);
    Stmt query(db_,
               // A group's members are its depth-0 rows: a child carrying the
               // group's id expires on its own clock, not the group's.
               "SELECT id, project_root, agent_preset, retention_class,"
               " CASE WHEN depth = 0 THEN group_id END, updated_at, created_at, message_count,"
               " (SELECT g.status FROM groups g"
               "  WHERE g.id = sessions.group_id AND sessions.depth = 0)"
               " FROM sessions WHERE pruned_at IS NULL"
               " AND (?1 OR (retention_class IS NOT NULL AND retention_class != 'keep')"
               "      OR (group_id IS NOT NULL AND depth = 0))"
               " AND (?2 IS NULL OR (group_id IS NOT NULL AND depth = 0)"
               "      OR EXISTS (SELECT 1 FROM json_each(?2) AS due"
               "                 WHERE due.key = retention_class AND updated_at <= due.value));",
               "failed to list retention candidates");
    sqlite3_bind_int(query.stmt, 1, include_keep ? 1 : 0);
    if (due_before) {
        sqlite3_bind_text(query.stmt, 2, due_json.c_str(), static_cast<int>(due_json.size()),
                          SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(query.stmt, 2);
    }
    std::vector<RetentionCandidate> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        RetentionCandidate candidate;
        candidate.session_id = ColumnTextOrEmpty(query.stmt, 0);
        candidate.project_root = ColumnTextOrEmpty(query.stmt, 1);
        candidate.agent_preset = ColumnTextOrEmpty(query.stmt, 2);
        if (sqlite3_column_type(query.stmt, 3) == SQLITE_TEXT) {
            candidate.retention_class = ColumnTextOrEmpty(query.stmt, 3);
        }
        if (sqlite3_column_type(query.stmt, 4) == SQLITE_TEXT) {
            candidate.group_id = ColumnTextOrEmpty(query.stmt, 4);
        }
        candidate.updated_at_unix_ms = sqlite3_column_int64(query.stmt, 5);
        candidate.created_at_unix_ms = sqlite3_column_int64(query.stmt, 6);
        candidate.message_count = sqlite3_column_int(query.stmt, 7);
        if (sqlite3_column_type(query.stmt, 8) == SQLITE_TEXT) {
            candidate.group_status = ColumnTextOrEmpty(query.stmt, 8);
        }
        out.push_back(std::move(candidate));
    }
    CheckRowLoopEnd(db_, rc, "failed to list retention candidates");
    return out;
}

std::vector<PurgeTarget> SessionDatabase::MarkPruned(const std::vector<std::string>& session_ids) {
    std::lock_guard lock(mu_);
    std::vector<PurgeTarget> marked;
    const std::int64_t now = NextTimestamp();
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin purge mark");
    try {
        // Each row alone: every session -- a child included -- has its own
        // class and its own expiry; purging one says nothing about another.
        for (const auto& id : session_ids) {
            Stmt mark(db_,
                      "UPDATE sessions SET pruned_at = COALESCE(pruned_at, ?1)"
                      " WHERE id = ?2 RETURNING project_root;",
                      "failed to mark a session pruned");
            sqlite3_bind_int64(mark.stmt, 1, now);
            sqlite3_bind_text(mark.stmt, 2, id.c_str(), -1, SQLITE_TRANSIENT);
            int rc = sqlite3_step(mark.stmt);
            if (rc == SQLITE_ROW) {
                marked.push_back({id, ColumnTextOrEmpty(mark.stmt, 0)});
                rc = sqlite3_step(mark.stmt);
            }
            CheckRowLoopEnd(db_, rc, "failed to mark a session pruned");
        }
        ExecChecked(db_, "COMMIT;", "failed to commit purge mark");
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
    return marked;
}

void SessionDatabase::PurgeTranscripts(const std::vector<std::string>& session_ids) {
    if (session_ids.empty()) return;
    {
        // Each session's floor exists before its snapshot and goes only once
        // the whole purge is over, on a throw too.
        std::lock_guard lock(mu_);
        for (const auto& id : session_ids) ++purge_stamp_floors_[id].purges;
    }
    struct ReleaseFloors {
        SessionDatabase& db;
        const std::vector<std::string>& ids;
        ~ReleaseFloors() {
            std::lock_guard lock(db.mu_);
            for (const auto& id : ids) {
                const auto floor = db.purge_stamp_floors_.find(id);
                if (floor != db.purge_stamp_floors_.end() && --floor->second.purges == 0) {
                    db.purge_stamp_floors_.erase(floor);
                }
            }
        }
    } release{*this, session_ids};
    DeleteTranscriptsChunked(db_, mu_, session_ids, /*only_existing=*/true,
                             [this](const std::string& id, std::int64_t stamp) {
                                 auto& floor = purge_stamp_floors_[id];
                                 floor.at = std::max(floor.at, stamp);
                             });
    std::lock_guard lock(mu_);
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin compaction purge");
    try {
        for (const auto& id : session_ids) {
            Stmt del(db_, "DELETE FROM compactions WHERE session_id = ?;",
                     "failed to purge compactions");
            sqlite3_bind_text(del.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(del.stmt) != SQLITE_DONE) {
                ThrowSqliteError(db_, "failed to purge compactions");
            }
        }
        ExecChecked(db_, "COMMIT;", "failed to commit compaction purge");
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
}

std::vector<PurgeTarget> SessionDatabase::UnfinishedPurges() const {
    std::lock_guard lock(mu_);
    // The rows themselves, not message_count: the count tracks the ACTIVE
    // transcript, so a marked row holding only discarded messages (a rewound
    // tail) would read as finished with its rows still on disk.
    Stmt query(db_,
               "SELECT id, project_root FROM sessions s WHERE pruned_at IS NOT NULL"
               " AND (EXISTS (SELECT 1 FROM messages m WHERE m.session_id = s.id)"
               "      OR EXISTS (SELECT 1 FROM compactions c WHERE c.session_id = s.id));",
               "failed to list unfinished purges");
    std::vector<PurgeTarget> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        out.push_back({ColumnTextOrEmpty(query.stmt, 0), ColumnTextOrEmpty(query.stmt, 1)});
    }
    CheckRowLoopEnd(db_, rc, "failed to list unfinished purges");
    return out;
}

void MergePluginOptions(nlohmann::json& options, const nlohmann::json& changes) {
    if (!options.is_object()) options = nlohmann::json::object();
    if (!changes.is_object()) return;
    for (const auto& [plugin, keys] : changes.items()) {
        if (!keys.is_object()) continue;
        nlohmann::json& slot = options[plugin];
        if (!slot.is_object()) slot = nlohmann::json::object();
        for (const auto& [key, value] : keys.items()) {
            if (value.is_null()) {
                slot.erase(key);
            } else {
                slot[key] = value;
            }
        }
        if (slot.empty()) options.erase(plugin);
    }
}

GroupRecord SessionDatabase::CreateGroup(const NewGroup& group, bool* created) {
    if (created != nullptr) *created = false;
    // The shape every reader of the row expects (DecodePluginOptions), checked
    // before anything is read or written: a keyed create that finds its group
    // is refused alike, and a bad value never reaches the table.
    const bool options_shaped =
        group.plugin_options.is_object() &&
        std::all_of(group.plugin_options.begin(), group.plugin_options.end(),
                    [](const nlohmann::json& keys) { return keys.is_object(); });
    if (!options_shaped) {
        throw std::invalid_argument(
            "a group's plugin options must be a JSON object of JSON objects (plugin name -> "
            "its options)");
    }
    std::lock_guard lock(mu_);
    const auto read_by = [this](const char* where, const std::string& a,
                                const std::string& b) -> std::optional<GroupRecord> {
        Stmt query(db_, (std::string(kGroupColumns) + " WHERE " + where + ";").c_str(),
                   "failed to read group");
        sqlite3_bind_text(query.stmt, 1, a.c_str(), -1, SQLITE_TRANSIENT);
        if (!b.empty()) sqlite3_bind_text(query.stmt, 2, b.c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(query.stmt);
        if (rc == SQLITE_ROW) return ReadGroupRow(query.stmt);
        CheckRowLoopEnd(db_, rc, "failed to read group");
        return std::nullopt;
    };
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin group create");
    try {
        // Idempotent by key, inside the transaction: a retry racing its own
        // first attempt finds the row instead of duplicating it.
        if (!group.idempotency_key.empty()) {
            if (auto existing = read_by("g.idempotency_key = ?1", group.idempotency_key, "")) {
                ExecChecked(db_, "COMMIT;", "failed to close group lookup");
                return *existing;
            }
        }
        if (group.launched_by_session_id) {
            RequireRow(db_, "SELECT 1 FROM sessions WHERE id = ?;",
                       *group.launched_by_session_id, "launching session");
        }
        const std::string id = GenerateUlid();
        std::string name = group.name;
        if (read_by("g.project_root = ?1 AND g.name = ?2", group.project_root, name)) {
            std::string suffix = id.substr(id.size() - kGroupNameSuffixChars);
            for (char& c : suffix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            name += "-" + suffix;
        }
        const std::int64_t now = NextTimestamp();
        Stmt insert(db_,
                    "INSERT INTO groups (id, name, project_root, tool, idempotency_key,"
                    " launched_by_session_id, retention_class, created_at, updated_at,"
                    " title, title_source, plugin_options)"
                    " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
                    "failed to create group");
        sqlite3_bind_text(insert.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 3, group.project_root.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 4, group.tool.c_str(), -1, SQLITE_TRANSIENT);
        BindTextOrNull(insert.stmt, 5, group.idempotency_key);
        BindOptionalText(insert.stmt, 6, group.launched_by_session_id);
        BindOptionalText(insert.stmt, 7, group.retention_class);
        sqlite3_bind_int64(insert.stmt, 8, now);
        sqlite3_bind_int64(insert.stmt, 9, now);
        sqlite3_bind_text(insert.stmt, 10, group.title.value_or("").c_str(), -1,
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 11, group.title ? "explicit" : "", -1, SQLITE_STATIC);
        const std::string options = group.plugin_options.dump();
        sqlite3_bind_text(insert.stmt, 12, options.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(insert.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to create group");
        }
        auto stored = read_by("g.id = ?1", id, "");
        // The row was inserted a statement ago in this transaction, so empty
        // means a broken store -- thrown, and rolled back, not dereferenced.
        if (!stored) throw std::runtime_error("failed to read back created group " + id);
        ExecChecked(db_, "COMMIT;", "failed to commit group create");
        if (created != nullptr) *created = true;
        return *stored;
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
}

std::optional<GroupRecord> SessionDatabase::GetGroup(const std::string& group_id) const {
    std::lock_guard lock(mu_);
    Stmt query(db_, (std::string(kGroupColumns) + " WHERE g.id = ?;").c_str(),
               "failed to read group");
    sqlite3_bind_text(query.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(query.stmt);
    if (rc == SQLITE_ROW) return ReadGroupRow(query.stmt);
    CheckRowLoopEnd(db_, rc, "failed to read group");
    return std::nullopt;
}

std::optional<GroupRecord> SessionDatabase::FindGroup(const std::string& project_root,
                                                      const std::string& name) const {
    std::lock_guard lock(mu_);
    Stmt query(db_,
               (std::string(kGroupColumns) + " WHERE g.project_root = ? AND g.name = ?;").c_str(),
               "failed to find group");
    sqlite3_bind_text(query.stmt, 1, project_root.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(query.stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(query.stmt);
    if (rc == SQLITE_ROW) return ReadGroupRow(query.stmt);
    CheckRowLoopEnd(db_, rc, "failed to find group");
    return std::nullopt;
}

std::vector<GroupRecord> SessionDatabase::ListGroups(
    const std::optional<std::string>& project_root, bool include_deleted,
    const GroupsPage& page) const {
    std::lock_guard lock(mu_);
    // last_activity is computed, so the cursor filters the outer select;
    // SELECT * keeps kGroupColumns' order, which ReadGroupRow reads by index.
    Stmt query(db_,
               ("SELECT * FROM (" + std::string(kGroupColumns) +
                " WHERE (?1 IS NULL OR g.project_root = ?1) AND (?2 OR g.deleted_at IS NULL))"
                " WHERE (?3 IS NULL OR last_activity < ?3 OR (last_activity = ?3 AND id > ?4))"
                " ORDER BY last_activity DESC, id ASC LIMIT ?5;")
                   .c_str(),
               "failed to list groups");
    BindOptionalText(query.stmt, 1, project_root);
    sqlite3_bind_int(query.stmt, 2, include_deleted ? 1 : 0);
    if (page.before_last_activity && page.before_id) {
        sqlite3_bind_int64(query.stmt, 3, *page.before_last_activity);
        sqlite3_bind_text(query.stmt, 4, page.before_id->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(query.stmt, 3);
        sqlite3_bind_null(query.stmt, 4);
    }
    // -1 is SQLite's "no limit".
    sqlite3_bind_int(query.stmt, 5, page.limit > 0 ? page.limit : -1);
    std::vector<GroupRecord> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) out.push_back(ReadGroupRow(query.stmt));
    CheckRowLoopEnd(db_, rc, "failed to list groups");
    return out;
}

std::map<std::string, int> SessionDatabase::CountGroupMembersAmong(
    const std::vector<std::string>& group_ids, const std::vector<std::string>& session_ids) const {
    std::map<std::string, int> counts;
    if (group_ids.empty() || session_ids.empty()) return counts;
    // JSON arrays, so a set of any size binds as one parameter (json_each);
    // encoded before the lock, like ListSessions'.
    const auto json_array = [](const std::vector<std::string>& values) {
        return nlohmann::json(values).dump(-1, ' ', false,
                                           nlohmann::json::error_handler_t::replace);
    };
    const std::string groups = json_array(group_ids);
    const std::string ids = json_array(session_ids);
    std::lock_guard lock(mu_);
    Stmt query(db_,
               "SELECT s.group_id, COUNT(*) FROM sessions s"
               " WHERE s.group_id IN (SELECT value FROM json_each(?1))"
               "   AND s.id IN (SELECT value FROM json_each(?2))"
               " GROUP BY s.group_id;",
               "failed to count group members");
    sqlite3_bind_text(query.stmt, 1, groups.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(query.stmt, 2, ids.c_str(), -1, SQLITE_TRANSIENT);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        counts[reinterpret_cast<const char*>(sqlite3_column_text(query.stmt, 0))] =
            sqlite3_column_int(query.stmt, 1);
    }
    CheckRowLoopEnd(db_, rc, "failed to count group members");
    return counts;
}

bool SessionDatabase::FinishGroup(const std::string& group_id, const std::string& status,
                                  const std::string& output_path) {
    std::lock_guard lock(mu_);
    // An empty output keeps whatever an earlier finish recorded: a retry
    // that only restates the status must not erase the report's path.
    Stmt update(db_,
                "UPDATE groups SET status = ?1,"
                " output_path = CASE WHEN ?2 = '' THEN output_path ELSE ?2 END,"
                " updated_at = ?3 WHERE id = ?4 AND deleted_at IS NULL;",
                "failed to finish group");
    sqlite3_bind_text(update.stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, output_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(update.stmt, 3, NextTimestamp());
    sqlite3_bind_text(update.stmt, 4, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) ThrowSqliteError(db_, "failed to finish group");
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::SetGroupRetention(const std::string& group_id,
                                        const std::string& retention_class) {
    std::lock_guard lock(mu_);
    bool found = false;
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin group retention");
    try {
        Stmt group(db_,
                   "UPDATE groups SET retention_class = ? WHERE id = ? AND deleted_at IS NULL;",
                   "failed to set group retention");
        sqlite3_bind_text(group.stmt, 1, retention_class.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(group.stmt, 2, group_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(group.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to set group retention");
        }
        found = sqlite3_changes(db_) == 1;
        if (!found) {
            ExecChecked(db_, "COMMIT;", "failed to close group retention");
            return false;
        }
        Stmt members(db_,
                     "UPDATE sessions SET retention_class = ?, retention_source = 'group'"
                     " WHERE group_id = ? AND depth = 0;",
                     "failed to set member retention");
        sqlite3_bind_text(members.stmt, 1, retention_class.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(members.stmt, 2, group_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(members.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to set member retention");
        }
        ExecChecked(db_, "COMMIT;", "failed to commit group retention");
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
    return found;
}

std::optional<std::string> SessionDatabase::RenameGroup(const std::string& group_id,
                                                        const std::string& name) {
    std::lock_guard lock(mu_);
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin group rename");
    try {
        std::string project_root;
        {
            Stmt read(db_, "SELECT project_root, name FROM groups WHERE id = ?"
                           " AND deleted_at IS NULL;",
                      "failed to read group");
            sqlite3_bind_text(read.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(read.stmt);
            if (rc != SQLITE_ROW) {
                CheckRowLoopEnd(db_, rc, "failed to read group");
                ExecChecked(db_, "COMMIT;", "failed to close group rename");
                return std::nullopt;
            }
            project_root = ColumnTextOrEmpty(read.stmt, 0);
            if (ColumnTextOrEmpty(read.stmt, 1) == name) {
                ExecChecked(db_, "COMMIT;", "failed to close group rename");
                return name;
            }
        }
        std::string stored = name;
        {
            Stmt taken(db_, "SELECT 1 FROM groups WHERE project_root = ? AND name = ? AND id != ?;",
                       "failed to check group name");
            sqlite3_bind_text(taken.stmt, 1, project_root.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(taken.stmt, 2, name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(taken.stmt, 3, group_id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(taken.stmt);
            if (rc == SQLITE_ROW) {
                std::string suffix = group_id.substr(group_id.size() - kGroupNameSuffixChars);
                for (char& c : suffix) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                stored += "-" + suffix;
            } else {
                CheckRowLoopEnd(db_, rc, "failed to check group name");
            }
        }
        Stmt update(db_, "UPDATE groups SET name = ?, updated_at = ? WHERE id = ?;",
                    "failed to rename group");
        sqlite3_bind_text(update.stmt, 1, stored.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(update.stmt, 2, NextTimestamp());
        sqlite3_bind_text(update.stmt, 3, group_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(update.stmt) != SQLITE_DONE) ThrowSqliteError(db_, "failed to rename group");
        ExecChecked(db_, "COMMIT;", "failed to commit group rename");
        return stored;
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
}

bool SessionDatabase::UpdateGroupTitle(const std::string& group_id, const std::string& title) {
    std::lock_guard lock(mu_);
    Stmt update(db_,
                "UPDATE groups SET title = ?, title_source = 'explicit', updated_at = ?"
                " WHERE id = ? AND deleted_at IS NULL;",
                "failed to set the group title");
    sqlite3_bind_text(update.stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(update.stmt, 2, NextTimestamp());
    sqlite3_bind_text(update.stmt, 3, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to set the group title");
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionDatabase::SetGroupTitleIfUntitled(const std::string& group_id,
                                              const std::string& title) {
    std::lock_guard lock(mu_);
    // updated_at stays: a generated title is not activity, and the group's
    // place in a list must not move because a namer finished.
    Stmt update(db_,
                "UPDATE groups SET title = ?, title_source = 'observer'"
                " WHERE id = ? AND title_source = '' AND deleted_at IS NULL;",
                "failed to set the group title");
    sqlite3_bind_text(update.stmt, 1, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(update.stmt, 2, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to set the group title");
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionDatabase::UpdateGroupPluginOptions(const std::string& group_id,
                                               const nlohmann::json& changes) {
    std::lock_guard lock(mu_);
    // The read and the write in one transaction: two changes landing together
    // each fold into what the other left, never into the same old value.
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin group options");
    try {
        nlohmann::json options;
        {
            Stmt read(db_, "SELECT plugin_options FROM groups WHERE id = ? AND deleted_at IS NULL;",
                      "failed to read group options");
            sqlite3_bind_text(read.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(read.stmt);
            if (rc != SQLITE_ROW) {
                CheckRowLoopEnd(db_, rc, "failed to read group options");
                ExecChecked(db_, "COMMIT;", "failed to close group options");
                return false;
            }
            options = DecodePluginOptions(group_id, ColumnTextOrEmpty(read.stmt, 0));
        }
        MergePluginOptions(options, changes);
        Stmt update(db_, "UPDATE groups SET plugin_options = ?, updated_at = ? WHERE id = ?;",
                    "failed to set group options");
        const std::string text = options.dump();
        sqlite3_bind_text(update.stmt, 1, text.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(update.stmt, 2, NextTimestamp());
        sqlite3_bind_text(update.stmt, 3, group_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(update.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to set group options");
        }
        ExecChecked(db_, "COMMIT;", "failed to commit group options");
        return true;
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
}

std::optional<std::string> SessionDatabase::FirstGroupMember(const std::string& group_id) const {
    std::lock_guard lock(mu_);
    Stmt query(db_,
               "SELECT id FROM sessions WHERE group_id = ? AND depth = 0"
               " AND pruned_at IS NULL ORDER BY created_at ASC, id ASC LIMIT 1;",
               "failed to read the group's first member");
    sqlite3_bind_text(query.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(query.stmt);
    if (rc == SQLITE_ROW) return ColumnTextOrEmpty(query.stmt, 0);
    CheckRowLoopEnd(db_, rc, "failed to read the group's first member");
    return std::nullopt;
}

bool SessionDatabase::AddToGroup(const std::string& group_id,
                                 const std::vector<std::string>& session_ids,
                                 std::vector<std::string>& refusals) {
    refusals.clear();
    std::lock_guard lock(mu_);
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin group add");
    try {
        std::optional<std::string> group_class;
        {
            Stmt group(db_, "SELECT retention_class, deleted_at FROM groups WHERE id = ?;",
                       "failed to read group");
            sqlite3_bind_text(group.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(group.stmt);
            if (rc != SQLITE_ROW) {
                CheckRowLoopEnd(db_, rc, "failed to read group");
                throw std::runtime_error("group not found: " + group_id);
            }
            if (sqlite3_column_type(group.stmt, 1) != SQLITE_NULL) {
                refusals.push_back(group_id + ": the group was deleted");
            }
            if (sqlite3_column_type(group.stmt, 0) == SQLITE_TEXT) {
                group_class = ColumnTextOrEmpty(group.stmt, 0);
            }
        }
        // Validate everything before writing anything.
        std::vector<std::string> joining;
        for (const auto& id : session_ids) {
            Stmt row(db_, "SELECT root_session_id, group_id FROM sessions WHERE id = ?;",
                     "failed to read session");
            sqlite3_bind_text(row.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
            const int rc = sqlite3_step(row.stmt);
            if (rc != SQLITE_ROW) {
                CheckRowLoopEnd(db_, rc, "failed to read session");
                refusals.push_back(id + ": no such session");
                continue;
            }
            if (sqlite3_column_type(row.stmt, 0) != SQLITE_NULL) {
                refusals.push_back(id + ": a child session is no group member; only a top-level session joins a group");
                continue;
            }
            if (sqlite3_column_type(row.stmt, 1) != SQLITE_NULL) {
                const std::string current = ColumnTextOrEmpty(row.stmt, 1);
                if (current != group_id) {
                    refusals.push_back(id + ": already in group " + current +
                                       "; a session belongs to one group");
                }
                continue;  // already here: a no-op
            }
            if (std::find(joining.begin(), joining.end(), id) == joining.end()) {
                joining.push_back(id);
            }
        }
        if (!refusals.empty()) {
            ExecChecked(db_, "ROLLBACK;", "failed to close group add");
            return false;
        }
        for (const auto& id : joining) {
            Stmt join(db_,
                      "UPDATE sessions SET group_id = ?1,"
                      " retention_class = CASE WHEN retention_source = 'default' AND ?2 IS NOT NULL"
                      "   THEN ?2 ELSE retention_class END,"
                      " retention_source = CASE WHEN retention_source = 'default' AND ?2 IS NOT NULL"
                      "   THEN 'group' ELSE retention_source END"
                      " WHERE id = ?3;",
                      "failed to join group");
            sqlite3_bind_text(join.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
            BindOptionalText(join.stmt, 2, group_class);
            sqlite3_bind_text(join.stmt, 3, id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(join.stmt) != SQLITE_DONE) ThrowSqliteError(db_, "failed to join group");
        }
        ExecChecked(db_, "COMMIT;", "failed to commit group add");
        return true;
    } catch (...) {
        BestEffortRollback(db_);
        throw;
    }
}

bool SessionDatabase::DeleteEmptyGroup(const std::string& group_id) {
    std::lock_guard lock(mu_);
    Stmt del(db_,
             "DELETE FROM groups WHERE id = ?1"
             " AND NOT EXISTS (SELECT 1 FROM sessions WHERE group_id = ?1);",
             "failed to delete an empty group");
    sqlite3_bind_text(del.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(del.stmt) != SQLITE_DONE) ThrowSqliteError(db_, "failed to delete group");
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::UnmarkGroupDeleted(const std::string& group_id) {
    std::lock_guard lock(mu_);
    Stmt update(db_, "UPDATE groups SET deleted_at = NULL WHERE id = ?;",
                "failed to unmark group deleted");
    sqlite3_bind_text(update.stmt, 1, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to unmark group deleted");
    }
    return sqlite3_changes(db_) == 1;
}

bool SessionDatabase::MarkGroupDeleted(const std::string& group_id) {
    std::lock_guard lock(mu_);
    const std::int64_t now = NextTimestamp();
    Stmt update(db_,
                "UPDATE groups SET deleted_at = COALESCE(deleted_at, ?1), updated_at = ?1"
                " WHERE id = ?2;",
                "failed to mark group deleted");
    sqlite3_bind_int64(update.stmt, 1, now);
    sqlite3_bind_text(update.stmt, 2, group_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(update.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to mark group deleted");
    }
    return sqlite3_changes(db_) == 1;
}

std::optional<SessionSummary> SessionDatabase::GetSession(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    // message_count is a maintained column (bumped in the append transaction,
    // backfilled by migration v2), not a correlated COUNT(*) -- the subquery
    // made every call pay O(messages-of-session) to fill a display field.
    CachedStmt query(db_, prepared_, kGetSessionSql, "failed to load session");
    sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    // The SessionExists ruling, swept here: a step failure is a STORE FAULT,
    // not a missing row. Returning nullopt for SQLITE_BUSY/SQLITE_IOERR/SQLITE_CORRUPT
    // made the resume handler answer "no such session" -- the one answer the
    // client cannot recover from -- for a session that was very much still on
    // disk, and the caller's unchecked dereference of the re-read below was UB
    // in the RPC handler. id is the PRIMARY KEY, so the first step decides:
    // ROW means present, DONE means genuinely absent, anything else throws.
    if (const int rc = sqlite3_step(query.stmt); rc != SQLITE_ROW) {
        CheckRowLoopEnd(db_, rc, "failed to load session");
        return std::nullopt;  // SQLITE_DONE: the row is not there
    }

    SessionSummary summary = ReadSummaryRow(query.stmt);
    summary.last_result_json = ColumnTextOrEmpty(query.stmt, 26);
    summary.system_prefix_prompt = ColumnTextOrEmpty(query.stmt, 27);
    // A value SQLite could not keep as an integer is damaged too: paused.
    summary.pause_state = sqlite3_column_type(query.stmt, 28) == SQLITE_INTEGER
                              ? PauseStateFromColumn(sqlite3_column_int(query.stmt, 28))
                              : PauseState::kPaused;
    return summary;
}

SessionDatabase::DeleteTree SessionDatabase::CountDeleteTree(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    // The delete sets, as DeleteSession computes them (each includes the
    // session itself, when it exists).
    const auto whole = CollectSubtree(db_, session_id, /*include_launched=*/true).size();
    const auto unit = CollectSubtree(db_, session_id, /*include_launched=*/false).size();
    DeleteTree tree;
    tree.sessions = whole > 0 ? static_cast<int>(whole - 1) : 0;
    tree.launched = static_cast<int>(whole - std::min(whole, unit));
    return tree;
}

bool SessionDatabase::SessionExists(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    // Deliberately NOT GetSession(): that carries the session's message_count,
    // which a presence check throws away. Paging a long transcript called this
    // once per page.
    CachedStmt query(db_, prepared_, "SELECT 1 FROM sessions WHERE id = ?;",
                     "failed to check session");
    sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(query.stmt);
    if (rc == SQLITE_ROW) return true;
    // A LOCKED DATABASE IS NOT A MISSING SESSION. Returning false for
    // SQLITE_BUSY/SQLITE_IOERR exactly as for an absent row made the RPC layer
    // answer "no such session" -- so a transient lock told the client its
    // session had been deleted, which is the one answer it cannot recover from.
    CheckRowLoopEnd(db_, rc, "failed to check session");
    return false;
}

std::vector<SessionSummary> SessionDatabase::ListSessions(const ListSessionsFilter& filter) const {
    // JSON arrays, so a set of any size binds as one parameter (json_each
    // expands it); nlohmann escapes ids and preset names exactly. Invalid
    // UTF-8 is replaced, not thrown: such a name matches nothing either way.
    // Encoded before the lock: an id set can run to thousands.
    const auto json_array = [](const std::vector<std::string>& values) {
        return nlohmann::json(values).dump(-1, ' ', false,
                                           nlohmann::json::error_handler_t::replace);
    };
    std::optional<std::string> ids_in;
    std::optional<std::string> ids_or_not_in;
    if (filter.ids) {
        ids_in = json_array(filter.ids->in);
        if (filter.ids->or_not_in) ids_or_not_in = json_array(*filter.ids->or_not_in);
    }
    std::optional<std::string> presets;
    if (!filter.agent_presets.empty()) presets = json_array(filter.agent_presets);
    std::optional<std::string> fold_exempt;
    if (!filter.fold_exempt.empty()) fold_exempt = json_array(filter.fold_exempt);

    std::lock_guard lock(mu_);
    // kSessionsPageSql (in the header) carries the full story of the cursor:
    // a PAIR, because the sort key is, and a `<= COALESCE` ceiling the planner
    // constrains on rather than a `? IS NULL OR` prefix it plans as a scan.
    // message_count is the maintained column (see GetSession), not a correlated
    // COUNT(*) that would make the page cost O(total messages).
    CachedStmt query(db_, prepared_, kSessionsPageSql.data(), "failed to list sessions");
    if (filter.project_root) {
        sqlite3_bind_text(query.stmt, 1, filter.project_root->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(query.stmt, 1);
    }
    if (filter.before_updated_at) {
        sqlite3_bind_int64(query.stmt, 2, *filter.before_updated_at);
    } else {
        sqlite3_bind_null(query.stmt, 2);
    }
    if (filter.before_id) {
        sqlite3_bind_text(query.stmt, 3, filter.before_id->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(query.stmt, 3);
    }
    // -1 is SQLite's "no limit", which keeps the unbounded case expressible for
    // a caller that genuinely wants every row.
    sqlite3_bind_int(query.stmt, 4, filter.limit > 0 ? filter.limit : -1);
    sqlite3_bind_int(query.stmt, 5, filter.roots_only ? 1 : 0);
    BindOptionalText(query.stmt, 6, filter.children_of);
    BindOptionalText(query.stmt, 7, filter.group_id);
    sqlite3_bind_int(query.stmt, 8, filter.include_pruned ? 1 : 0);
    BindOptionalText(query.stmt, 9, ids_in);
    BindOptionalText(query.stmt, 10, ids_or_not_in);
    // kSessionsPageSql spells each class's bit as a literal (1, 2, 4, 8):
    // reordering the enum must fail here, not silently filter the wrong rows.
    static_assert(static_cast<int>(OutcomeClass::kNone) == 0 &&
                      static_cast<int>(OutcomeClass::kDone) == 1 &&
                      static_cast<int>(OutcomeClass::kFailed) == 2 &&
                      static_cast<int>(OutcomeClass::kCutOff) == 3,
                  "kSessionsPageSql's outcome bits follow OutcomeClass's ordinals");
    int outcome_bits = 0;
    for (const OutcomeClass outcome : filter.outcomes) {
        outcome_bits |= 1 << static_cast<int>(outcome);
    }
    sqlite3_bind_int(query.stmt, 11, outcome_bits);
    BindOptionalText(query.stmt, 12, presets);
    BindOptionalText(query.stmt, 13, filter.root_session_id);
    BindOptionalText(query.stmt, 14, fold_exempt);

    std::vector<SessionSummary> out;
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        out.push_back(ReadSummaryRow(query.stmt));
    }
    CheckRowLoopEnd(db_, rc, "failed to list sessions");
    return out;
}

MessagePage SessionDatabase::GetMessagesPage(const std::string& session_id,
                                             std::optional<std::int64_t> before_seq,
                                             int limit) const {
    if (limit <= 0) {
        throw std::runtime_error("GetMessagesPage: limit must be > 0");
    }
    // Keyset pagination: the predicate is an index seek, so a page of a 1M-token
    // history costs the same as a page of a short one. Fetch one probe row past
    // the page to compute has_more without a second COUNT query.
    //
    // The cursor sentinel is INT64_MAX, not a `?2 IS NULL` branch. The branch
    // looks cleaner but defeats the planner: with `OR` binding a NULL, SQLite
    // plans this as equality on session_id and a plain index walk from
    // MAX(seq) -- every page request re-walked the whole range above the
    // cursor, so paging an n-message transcript was O(n) per page and O(n^2)
    // total. COALESCE folds the "no cursor" case into the same comparison, the
    // planner constrains on seq, and any real cursor is an exact seek. The
    // sentinel cannot collide with a row: seq values here are row indices.
    std::vector<RawRow> rows;
    bool has_more = false;
    {
        std::lock_guard lock(mu_);
        CachedStmt query(db_, prepared_, kMessagesPageSql.data(), "failed to page messages");
        sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (before_seq) {
            sqlite3_bind_int64(query.stmt, 2, *before_seq);
        } else {
            sqlite3_bind_null(query.stmt, 2);
        }
        // int64, not `limit + 1` as int: a limit at INT_MAX would overflow the
        // increment and bind a negative LIMIT, which SQLite reads as "no limit" --
        // a full-transcript materialization instead of a page.
        sqlite3_bind_int64(query.stmt, 3, static_cast<std::int64_t>(limit) + 1);

        // Collect raw rows under the lock; decode after. This is the hottest
        // read path (every scrollback page, every HistoryWindow read), and the
        // JSON parse under mu_ stalled every other session's appends and reads
        // for the whole page -- the LoadMessages fix, swept here rather than
        // rediscovered per call site.
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
            if (static_cast<int>(rows.size()) == limit) {
                has_more = true;
                // Deliberately leaves rc == SQLITE_ROW: this loop ends early ON
                // PURPOSE when the probe row appears, which is not an error and
                // must not be checked as one.
                break;
            }
            RawRow row;
            row.seq = sqlite3_column_int64(query.stmt, 0);
            row.json = ColumnTextOrEmpty(query.stmt, 1);  // NULL: empty, refused by the decoder
            row.token_count = sqlite3_column_int(query.stmt, 2);
            row.created_at = sqlite3_column_int64(query.stmt, 3);
            row.attribution.agent_preset = ColumnTextOrEmpty(query.stmt, 4);
            row.attribution.model = ColumnTextOrEmpty(query.stmt, 5);
            row.attribution.sent_by = ColumnTextOrEmpty(query.stmt, 6);
            rows.push_back(std::move(row));
        }
        // Reached only when the scan ran out of rows, so anything but DONE is a
        // real failure. Returning short here reported has_more = false, which
        // renders a truncated page as the top of the transcript.
        if (!has_more) {
            CheckRowLoopEnd(db_, rc, "failed to read message page");
        }
    }

    // Strict decode OUTSIDE the lock: a row that cannot be parsed is surfaced
    // here, at read time, rather than smuggled to the client as garbage. The
    // decoded message is trusted wholesale; the role column exists for
    // SQL-level filtering, not as a second source of truth.
    MessagePage page;
    page.has_more = has_more;
    page.messages = DecodeRows(std::move(rows));
    return page;
}

MessagePage SessionDatabase::GetMessagesPageAfter(const std::string& session_id,
                                                  std::int64_t after_seq, int limit) const {
    if (limit <= 0) {
        throw std::runtime_error("GetMessagesPageAfter: limit must be > 0");
    }
    // Same planner discipline as GetMessagesPage (its comment): a bound
    // cursor is an exact index seek, the probe row computes has_more without
    // a COUNT, and raw rows are collected under the lock and decoded after
    // it is released.
    std::vector<RawRow> rows;
    bool has_more = false;
    {
        std::lock_guard lock(mu_);
        CachedStmt query(db_, prepared_, kMessagesPageAfterSql.data(), "failed to page messages after seq");
        sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(query.stmt, 2, after_seq);
        sqlite3_bind_int64(query.stmt, 3, static_cast<std::int64_t>(limit) + 1);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
            if (static_cast<int>(rows.size()) == limit) {
                has_more = true;   // more NEWER rows remain (see the SQL comment)
                break;
            }
            RawRow row;
            row.seq = sqlite3_column_int64(query.stmt, 0);
            row.json = ColumnTextOrEmpty(query.stmt, 1);  // NULL: empty, refused by the decoder
            row.token_count = sqlite3_column_int(query.stmt, 2);
            row.created_at = sqlite3_column_int64(query.stmt, 3);
            row.attribution.agent_preset = ColumnTextOrEmpty(query.stmt, 4);
            row.attribution.model = ColumnTextOrEmpty(query.stmt, 5);
            row.attribution.sent_by = ColumnTextOrEmpty(query.stmt, 6);
            rows.push_back(std::move(row));
        }
        if (!has_more) {
            CheckRowLoopEnd(db_, rc, "failed to read message page after seq");
        }
    }
    MessagePage page;
    page.has_more = has_more;
    page.messages = DecodeRows(std::move(rows));   // ascending by seq
    return page;
}

std::vector<StoredMessage> SessionDatabase::LoadMessages(const std::string& session_id) const {
    // Ascending, no limit on the RESULT: the caller (resume) needs the whole
    // working history in order. -1 selects from the start.
    return LoadMessagesFrom(session_id, -1);
}

std::int64_t SessionDatabase::LastMessageSeq(const std::string& session_id) const {
    std::lock_guard lock(mu_);
    return ActiveLastSeq(db_, prepared_, session_id);
}

CompactionStamp SessionDatabase::SaveCompactionCheckpoint(const std::string& session_id,
                                                          std::int64_t boundary_seq,
                                                          const llm::Message& summary,
                                                          const CompactionMeta& meta) {
    // Encode outside the mutex, same ruling as AppendMessage: the summary is
    // model output and dump() throws type_error.316 on invalid UTF-8, so the
    // replace handler is required -- but the DOM plus dump need not run while
    // every other session waits on mu_.
    const std::string content_json =
        MessageToJson(summary).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    std::lock_guard lock(mu_);

    // A new record per compaction. at_seq is read here, in the same statement,
    // from the ACTIVE transcript: the compaction ran after its last message.
    CachedStmt insert(db_, prepared_,
                      "INSERT INTO compactions (session_id, boundary_seq, at_seq,"
                      " summary_content_json, folded_messages, tokens_before, tokens_after,"
                      " trigger_kind, warning, skipped, active, created_at,"
                      " reported_tokens_before)"
                      " VALUES (?1, ?2,"
                      " COALESCE((SELECT MAX(seq) FROM messages"
                      "           WHERE session_id = ?1 AND discarded = 0), ?2),"
                      " ?3, ?4, ?5, ?6, ?7, ?9, ?10, ?11, ?8, ?12)"
                      " RETURNING at_seq, created_at;",
                      "failed to save compaction checkpoint");
    sqlite3_bind_text(insert.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert.stmt, 2, boundary_seq);
    // STATIC + explicit length, same reasoning as the append path: content can
    // be large, ~CachedStmt clears bindings, nothing retains the pointer.
    sqlite3_bind_text(insert.stmt, 3, content_json.data(), static_cast<int>(content_json.size()),
                      SQLITE_STATIC);
    sqlite3_bind_int64(insert.stmt, 4, meta.folded_messages);
    sqlite3_bind_int64(insert.stmt, 5, meta.tokens_before);
    sqlite3_bind_int64(insert.stmt, 6, meta.tokens_after);
    sqlite3_bind_text(insert.stmt, 7, meta.trigger.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert.stmt, 8, NextTimestamp());
    sqlite3_bind_text(insert.stmt, 9, meta.warning.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(insert.stmt, 10, meta.skipped ? 1 : 0);
    // A skipped record is a notice, never a checkpoint.
    sqlite3_bind_int(insert.stmt, 11, meta.skipped ? 0 : 1);
    sqlite3_bind_int64(insert.stmt, 12, meta.reported_tokens_before);
    if (sqlite3_step(insert.stmt) != SQLITE_ROW) {
        ThrowSqliteError(db_, "failed to save compaction checkpoint");
    }
    const CompactionStamp stamp{sqlite3_column_int64(insert.stmt, 0),
                                sqlite3_column_int64(insert.stmt, 1)};
    if (sqlite3_step(insert.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to save compaction checkpoint");
    }
    return stamp;
}

void SessionDatabase::ClearCompactionCheckpoint(const std::string& session_id) {
    std::lock_guard lock(mu_);
    CachedStmt clear(db_, prepared_, "UPDATE compactions SET active = 0 WHERE session_id = ?;",
                     "failed to clear compaction checkpoint");
    sqlite3_bind_text(clear.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(clear.stmt) != SQLITE_DONE) {
        ThrowSqliteError(db_, "failed to clear compaction checkpoint");
    }
}

std::optional<CompactionCheckpoint> SessionDatabase::LoadCompactionCheckpoint(
    const std::string& session_id) const {
    std::string json;
    CompactionCheckpoint out;
    {
        std::lock_guard lock(mu_);
        CachedStmt query(db_, prepared_,
                         "SELECT boundary_seq, summary_content_json, created_at, at_seq"
                         " FROM compactions WHERE session_id = ? AND active = 1"
                         " ORDER BY boundary_seq DESC, id DESC LIMIT 1;",
                         "failed to load compaction checkpoint");
        sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(query.stmt);
        if (rc == SQLITE_DONE) return std::nullopt;  // no checkpoint: clean, not an error
        if (rc != SQLITE_ROW) ThrowSqliteError(db_, "failed to load compaction checkpoint");
        out.boundary_seq = sqlite3_column_int64(query.stmt, 0);
        json = ColumnTextOrEmpty(query.stmt, 1);  // NULL: empty, refused by the decoder
        out.created_at_unix_ms = sqlite3_column_int64(query.stmt, 2);
        out.at_seq = sqlite3_column_int64(query.stmt, 3);
        // LIMIT 1, so exactly one row; confirm the scan is over rather than
        // trusting that (BUSY/IOERR must not read as "done").
        CheckRowLoopEnd(db_, sqlite3_step(query.stmt), "failed to load compaction checkpoint");
    }
    // Strict decode outside the lock, same as the message read paths: an
    // undecodable summary is corruption and must surface, not silently
    // truncate the resumed view.
    out.summary = JsonToMessage(nlohmann::json::parse(json));
    out.session_id = session_id;
    return out;
}

std::vector<CompactionRecord> SessionDatabase::LoadCompactionRecords(
    const std::string& session_id, std::int64_t from_seq, std::int64_t to_seq) const {
    struct Raw {
        CompactionRecord record;
        std::string json;
    };
    std::vector<Raw> raw;
    {
        std::lock_guard lock(mu_);
        CachedStmt query(db_, prepared_,
                         "SELECT boundary_seq, at_seq, summary_content_json, folded_messages,"
                         " tokens_before, tokens_after, trigger_kind, created_at, warning, skipped,"
                         " reported_tokens_before"
                         " FROM compactions WHERE session_id = ? AND at_seq >= ? AND at_seq <= ?"
                         " ORDER BY at_seq ASC, id ASC;",
                         "failed to load compaction records");
        sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(query.stmt, 2, from_seq);
        sqlite3_bind_int64(query.stmt, 3, to_seq);
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
            Raw row;
            row.record.boundary_seq = sqlite3_column_int64(query.stmt, 0);
            row.record.at_seq = sqlite3_column_int64(query.stmt, 1);
            row.json = ColumnTextOrEmpty(query.stmt, 2);  // NULL: empty, refused by the decoder
            row.record.meta.folded_messages = sqlite3_column_int64(query.stmt, 3);
            row.record.meta.tokens_before = sqlite3_column_int64(query.stmt, 4);
            row.record.meta.tokens_after = sqlite3_column_int64(query.stmt, 5);
            if (const auto* trigger = sqlite3_column_text(query.stmt, 6)) {
                row.record.meta.trigger = reinterpret_cast<const char*>(trigger);
            }
            row.record.created_at_unix_ms = sqlite3_column_int64(query.stmt, 7);
            if (const auto* warning = sqlite3_column_text(query.stmt, 8)) {
                row.record.meta.warning = reinterpret_cast<const char*>(warning);
            }
            row.record.meta.skipped = sqlite3_column_int(query.stmt, 9) != 0;
            row.record.meta.reported_tokens_before = sqlite3_column_int64(query.stmt, 10);
            raw.push_back(std::move(row));
        }
        CheckRowLoopEnd(db_, rc, "failed to load compaction records");
    }
    std::vector<CompactionRecord> out;
    out.reserve(raw.size());
    for (auto& row : raw) {
        row.record.summary = JsonToMessage(nlohmann::json::parse(row.json));
        out.push_back(std::move(row.record));
    }
    return out;
}

std::vector<StoredMessage> SessionDatabase::LoadMessagesFrom(const std::string& session_id,
                                                             std::int64_t after_seq) const {
    // Strict decode, same as the paging path -- an undecodable row is
    // corruption or a newer binary's work, and must surface as an error
    // rather than as a silently truncated history that would then be
    // re-persisted. The seq floor keeps a checkpoint-resumed long session's
    // load proportional to the kept context.
    //
    // CHUNKED, not one unbounded SELECT: mu_ is the one lock every session's
    // appends and reads serialize on. A never-compacted session resuming at
    // this project's stated 512k-1M-token scale -- or a checkpointed one with
    // a long tail past its checkpoint -- is exactly the load whose
    // single-query form held that lock, and stalled every OTHER session's
    // in-flight turn, for the time it took to walk and collect the whole
    // range. Releasing the lock between chunks lets a long resume interleave
    // with other sessions' appends instead of blocking them for its whole
    // duration; each chunk still collects its rows under the lock
    // (CollectRows is a caller-holds-mu_ contract), and only the JSON decode
    // -- the expensive half -- runs outside it.
    //
    // NOT A SNAPSHOT across chunks: there is one connection, so a read
    // transaction cannot stay open while other sessions write. That is safe
    // for every caller because nothing else rewrites THIS session's active
    // transcript meanwhile -- appends only add rows past the cursor, a resume
    // loads a session no Session object holds yet (the registry's reservation),
    // and the rewinder runs on the session's own worker, which is its only
    // writer. (Deleting a session that is being resumed is the registry's
    // race to close, not this read's.)
    std::vector<StoredMessage> out;
    while (true) {
        std::vector<RawRow> rows;
        {
            std::lock_guard lock(mu_);
            CachedStmt query(db_, prepared_,
                             "SELECT seq, content_json, token_count, created_at, agent_preset,"
                             " model, sent_by FROM messages"
                             " WHERE session_id = ?1 AND discarded = 0 AND seq > ?2"
                             " ORDER BY seq ASC LIMIT ?3;",
                             "failed to load messages");
            sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(query.stmt, 2, after_seq);
            sqlite3_bind_int64(query.stmt, 3, kRowsPerLockedChunk);
            // THE RESUME PATH, and the most damaging place to return short: a
            // partial read becomes the loop's working history while
            // SqliteHistoryStore keeps appending at MAX(seq) + 1, so the
            // session runs on a transcript with a hole in it and nothing
            // ever says so.
            rows = CollectRows(query.stmt, db_, "failed to load messages");
        }
        if (rows.empty()) break;
        after_seq = rows.back().seq;  // exclusive cursor for the next chunk
        const bool full_chunk = rows.size() == static_cast<std::size_t>(kRowsPerLockedChunk);

        // Decode OUTSIDE the lock. The JSON parse is the expensive part of a
        // large resume, and holding the one database mutex through it would
        // stall every other session's appends and reads for the whole load.
        auto decoded = DecodeRows(std::move(rows));
        out.insert(out.end(), std::make_move_iterator(decoded.begin()),
                   std::make_move_iterator(decoded.end()));
        if (!full_chunk) break;  // a short chunk is the last one
    }
    return out;
}

std::optional<StoredMessage> SessionDatabase::LoadMessage(const std::string& session_id,
                                                          std::int64_t seq) const {
    // Raw row collected under mu_, decoded OUTSIDE it -- the same discipline
    // every other read path follows (DecodeRows after the lock). This was the
    // one read that ran the JSON conversion under mu_, stalling every other
    // session behind a multi-hundred-KB tool result's parse.
    struct RawRow {
        std::string json;
        int token_count = 0;
        std::int64_t created_at = 0;
        MessageAttribution attribution;
    };
    std::optional<RawRow> raw;
    {
        std::lock_guard lock(mu_);
        // discarded = 0 in the predicate: a discarded seq IS found by this query
        // as "absent", which is exactly what the rewind path's validation wants --
        // a rewound-away position is not a rewindable one. Strict decode, same
        // contract as every other read path.
        CachedStmt query(db_, prepared_,
                         "SELECT content_json, token_count, created_at, agent_preset, model,"
                         " sent_by"
                         " FROM messages WHERE session_id = ?1 AND seq = ?2 AND discarded = 0;",
                         "failed to load message");
        sqlite3_bind_text(query.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(query.stmt, 2, seq);
        const int rc = sqlite3_step(query.stmt);
        if (rc == SQLITE_DONE) return std::nullopt;
        if (rc != SQLITE_ROW) ThrowSqliteError(db_, "failed to load message");
        raw = RawRow{};
        const char* json_text = reinterpret_cast<const char*>(sqlite3_column_text(query.stmt, 0));
        raw->json = json_text != nullptr ? json_text : "";
        raw->token_count = sqlite3_column_int(query.stmt, 1);
        raw->created_at = sqlite3_column_int64(query.stmt, 2);
        raw->attribution.agent_preset = ColumnTextOrEmpty(query.stmt, 3);
        raw->attribution.model = ColumnTextOrEmpty(query.stmt, 4);
        raw->attribution.sent_by = ColumnTextOrEmpty(query.stmt, 5);
        // PRIMARY KEY is (id), UNIQUE is (session_id, seq): confirm the scan is
        // over rather than trusting that one row was all there was.
        CheckRowLoopEnd(db_, sqlite3_step(query.stmt), "failed to load message");
    }

    StoredMessage stored;
    stored.seq = seq;
    stored.message = JsonToMessage(nlohmann::json::parse(raw->json));
    stored.token_count = raw->token_count;
    stored.created_at_unix_ms = raw->created_at;
    stored.attribution = std::move(raw->attribution);
    return stored;
}

std::int64_t SessionDatabase::SetDiscardedAfter(const std::string& session_id,
                                                std::int64_t target_seq,
                                                std::int64_t* active_last_seq) {
    std::lock_guard lock(mu_);
    std::int64_t marked = 0;
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin discard");
    try {
        // Idempotent by construction: rows already discarded from an earlier,
        // deeper rewind are not matched by discarded = 0, so moving the cursor
        // further back marks exactly the newly-discarded range.
        CachedStmt mark(db_, prepared_,
                        "UPDATE messages SET discarded = 1"
                        " WHERE session_id = ?1 AND seq >= ?2 AND discarded = 0;",
                        "failed to discard messages");
        sqlite3_bind_text(mark.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(mark.stmt, 2, target_seq);
        if (sqlite3_step(mark.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to discard messages");
        }
        marked = sqlite3_changes(db_);

        // A checkpoint whose summary covers the cut (boundary_seq >= target)
        // describes turns that are now discarded: it goes inactive with the
        // cut, atomically. Left to a later transaction, a crash in between
        // resumed [summary + LoadAfter(boundary)] -- the discarded turns back
        // in context -- and a fork copied the stale checkpoint verbatim.
        CachedStmt retire(db_, prepared_,
                          "UPDATE compactions SET active = 0"
                          " WHERE session_id = ?1 AND active = 1 AND boundary_seq >= ?2;",
                          "failed to retire over-covering compaction checkpoints");
        sqlite3_bind_text(retire.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(retire.stmt, 2, target_seq);
        if (sqlite3_step(retire.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to retire over-covering compaction checkpoints");
        }

        // message_count is the ACTIVE count now. Recomputed rather than
        // decremented by `marked`: one exact statement on a path a human
        // invoked beats two decrement rules that can drift, and the touch
        // keeps the picker's sort key honest about the session's activity.
        CachedStmt count(db_, prepared_,
                         "UPDATE sessions SET message_count ="
                         " (SELECT COUNT(*) FROM messages WHERE session_id = ?1 AND discarded = 0),"
                         " updated_at = ?2 WHERE id = ?1;",
                         "failed to recount session messages");
        sqlite3_bind_text(count.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(count.stmt, 2, NextTimestamp());
        if (sqlite3_step(count.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to recount session messages");
        }
        if (active_last_seq != nullptr) *active_last_seq = ActiveLastSeq(db_, prepared_, session_id);

        ExecChecked(db_, "COMMIT;", "failed to commit discard");
    } catch (...) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err) != SQLITE_OK && err) {
            sqlite3_free(err);
        }
        throw;
    }
    return marked;
}

std::int64_t SessionDatabase::UnmarkDiscarded(const std::string& session_id,
                                              std::int64_t* active_last_seq) {
    std::lock_guard lock(mu_);
    std::int64_t restored = 0;
    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin restore");
    try {
        CachedStmt unmark(db_, prepared_,
                          "UPDATE messages SET discarded = 0"
                          " WHERE session_id = ?1 AND discarded = 1;",
                          "failed to restore discarded messages");
        sqlite3_bind_text(unmark.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(unmark.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to restore discarded messages");
        }
        restored = sqlite3_changes(db_);

        // Same recount as the mark path: the picker's count is the ACTIVE
        // count, whichever way the cursor last moved. Nothing restored is a
        // refused redo, which must not move the row's updated_at (the
        // picker's sort key).
        if (restored > 0) {
            CachedStmt count(
                db_, prepared_,
                "UPDATE sessions SET message_count ="
                " (SELECT COUNT(*) FROM messages WHERE session_id = ?1 AND discarded = 0),"
                " updated_at = ?2 WHERE id = ?1;",
                "failed to recount session messages");
            sqlite3_bind_text(count.stmt, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(count.stmt, 2, NextTimestamp());
            if (sqlite3_step(count.stmt) != SQLITE_DONE) {
                ThrowSqliteError(db_, "failed to recount session messages");
            }
        }
        if (active_last_seq != nullptr) *active_last_seq = ActiveLastSeq(db_, prepared_, session_id);

        ExecChecked(db_, "COMMIT;", "failed to commit restore");
    } catch (...) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err) != SQLITE_OK && err) {
            sqlite3_free(err);
        }
        throw;
    }
    return restored;
}

SessionSummary SessionDatabase::ForkSession(const std::string& source_session_id,
                                            const std::string& name,
                                            const std::optional<std::string>& agent_preset_override) {
    std::lock_guard lock(mu_);
    const std::int64_t now = NextTimestamp();
    const std::string id = GenerateUlid();
    // An explicit name wins; otherwise the fork is named after its source
    // ("fork of <name>", set inside the transaction once the source row is
    // read) as a 'default' name -- default naming leaves it alone, the titler
    // may still retitle it, a /rename overrides it. An unnamed source leaves
    // the fork to the free default-naming rule.
    std::string fork_name = name;
    std::string name_source = name.empty() ? "" : "explicit";
    int copied = 0;
    std::string project_root, agent_preset;
    // The source's persisted model override, read in the transaction below.
    // nullopt = the source row's column is NULL (no override), and the fork
    // row gets NULL too rather than an empty string.
    std::optional<std::string> source_model;

    ExecChecked(db_, "BEGIN IMMEDIATE;", "failed to begin fork");
    try {
        // Source validation inside the transaction: it must exist. A child
        // session forks like any other: the fork is a top-level peer of it.
        Stmt source(db_, "SELECT project_root, agent_preset, model, name,"
                         " pruned_at FROM sessions WHERE id = ?1;",
                    "failed to read the source session");
        sqlite3_bind_text(source.stmt, 1, source_session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (const int rc = sqlite3_step(source.stmt); rc != SQLITE_ROW) {
            // Only a clean end of rows means "no such session": a BUSY or
            // IOERR named as one sent the user hunting for a session that
            // exists.
            CheckRowLoopEnd(db_, rc, "failed to read the source session");
            throw std::runtime_error("cannot fork '" + source_session_id +
                                     "': no such session");
        }
        // A run record has no transcript to copy: refused, not forked empty.
        if (sqlite3_column_type(source.stmt, 4) != SQLITE_NULL) {
            throw std::runtime_error("cannot fork '" + source_session_id +
                                     "': its transcript was pruned; only the run record is left");
        }
        project_root = reinterpret_cast<const char*>(sqlite3_column_text(source.stmt, 0));
        agent_preset = reinterpret_cast<const char*>(sqlite3_column_text(source.stmt, 1));
        if (fork_name.empty()) {
            const std::string source_name =
                reinterpret_cast<const char*>(sqlite3_column_text(source.stmt, 3));
            if (!source_name.empty()) {
                fork_name = "fork of " + source_name;
                name_source = "default";
            }
        }
        // The persisted model override rides along: a fork's whole point is
        // "try it on another model from HERE", and "here" includes the model
        // the user pinned with /model (v8). Dropping it forked a /model
        // session onto its preset's default model -- a different starting
        // point than the one the user was looking at. (The v10
        // subagent_model column is no longer read or written: that choice is
        // the subagents plugin's now, kept in its own storage.)
        const bool have_source_model = sqlite3_column_type(source.stmt, 2) != SQLITE_NULL;
        if (have_source_model) {
            source_model = reinterpret_cast<const char*>(sqlite3_column_text(source.stmt, 2));
        }

        // Mint the child row: a top-level session with fork provenance. The
        // source's project_root/agent_preset and any persisted model overrides
        // carry over (the registry's CreateSession params can still override
        // the preset via its own resolve path).
        // A fork is the user deliberately keeping a line of work: kept until
        // they say otherwise, whatever class its source ran under.
        Stmt insert(db_, "INSERT INTO sessions (id, name, name_source,"
                         " project_root, agent_preset, created_at, updated_at,"
                         " forked_from_session_id, model, origin,"
                         " retention_class, retention_source)"
                         " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 'fork', 'keep', 'default');",
                    "failed to create forked session");
        sqlite3_bind_text(insert.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 2, fork_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 3, name_source.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt, 4, project_root.c_str(), -1, SQLITE_TRANSIENT);
        const std::string& effective_preset = agent_preset_override ? *agent_preset_override
                                                                    : agent_preset;
        sqlite3_bind_text(insert.stmt, 5, effective_preset.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insert.stmt, 6, now);
        sqlite3_bind_int64(insert.stmt, 7, now);
        sqlite3_bind_text(insert.stmt, 8, source_session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (source_model) {
            sqlite3_bind_text(insert.stmt, 9, source_model->c_str(), -1, SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_null(insert.stmt, 9);
        }
        if (sqlite3_step(insert.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to create forked session");
        }

        // The copy: every active row, SEQS VERBATIM. No tail needs trimming:
        // the store never holds a half-finished tool round (AppendRound
        // commits the call and its results together), so the active
        // transcript is always a clean copy. Seq spaces are per-session
        // (UNIQUE(session_id, seq)), reads are keyset-paged within one
        // session, and appends continue from MAX(seq)+1 -- nothing requires a
        // child's seq space to start at zero, and keeping the source's
        // numbers means a copied checkpoint needs no renumbering.
        Stmt copy(db_, "INSERT INTO messages (session_id, seq, role, content_json,"
                       " token_count, created_at, agent_preset, model, sent_by)"
                       " SELECT ?1, seq, role, content_json, token_count, created_at,"
                       " agent_preset, model, sent_by"
                       " FROM messages WHERE session_id = ?2 AND discarded = 0;",
                  "failed to copy messages into the fork");
        sqlite3_bind_text(copy.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(copy.stmt, 2, source_session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(copy.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to copy messages into the fork");
        }
        copied = sqlite3_changes(db_);

        // Compaction records ride along verbatim -- the seqs they point at
        // were copied verbatim too, so no renumbering. `active` is copied as
        // well: a record the source had deactivated (/clear) must not become
        // the child's checkpoint.
        Stmt copy_compactions(db_, "INSERT INTO compactions (session_id, boundary_seq, at_seq,"
                                   " summary_content_json, folded_messages, tokens_before,"
                                   " tokens_after, trigger_kind, warning, skipped, active,"
                                   " created_at, reported_tokens_before)"
                                   " SELECT ?1, boundary_seq, at_seq, summary_content_json,"
                                   " folded_messages, tokens_before, tokens_after, trigger_kind,"
                                   " warning, skipped, active, created_at, reported_tokens_before"
                                   " FROM compactions WHERE session_id = ?2 ORDER BY id;",
                              "failed to copy the compaction records");
        sqlite3_bind_text(copy_compactions.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(copy_compactions.stmt, 2, source_session_id.c_str(), -1,
                          SQLITE_TRANSIENT);
        if (sqlite3_step(copy_compactions.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to copy the compaction records");
        }

        // Maintain the count the same way every other path does.
        Stmt count(db_, "UPDATE sessions SET message_count = ?2 WHERE id = ?1;",
                   "failed to set the forked session's message count");
        sqlite3_bind_text(count.stmt, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(count.stmt, 2, copied);
        if (sqlite3_step(count.stmt) != SQLITE_DONE) {
            ThrowSqliteError(db_, "failed to set the forked session's message count");
        }

        ExecChecked(db_, "COMMIT;", "failed to commit fork");
    } catch (...) {
        char* err = nullptr;
        if (sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &err) != SQLITE_OK && err) {
            sqlite3_free(err);
        }
        throw;
    }

    SessionSummary summary;
    summary.session_id = id;
    summary.name = std::move(fork_name);
    summary.name_source = std::move(name_source);
    summary.project_root = std::move(project_root);
    // The EFFECTIVE preset -- the override when one was given -- so the row and
    // the summary always describe what this fork will actually run.
    summary.agent_preset =
        agent_preset_override ? *agent_preset_override : std::move(agent_preset);
    summary.created_at_unix_ms = now;
    summary.updated_at_unix_ms = now;
    summary.message_count = copied;
    summary.forked_from_session_id = source_session_id;
    // The overrides the fork row now carries: the request's preset override
    // already landed above; the source's model choices were copied verbatim
    // in the transaction.
    summary.model = std::move(source_model);
    summary.origin = "fork";
    summary.retention_class = "keep";
    summary.retention_source = "default";
    return summary;
}

std::filesystem::path ResolveSessionDbPath(const std::string& configured) {
    if (configured.empty()) return common::DataDir() / "sessions.db";
    const std::filesystem::path path(configured);
    if (path.is_absolute()) return path;
    return common::DataDir() / path;
}

}  // namespace minimal::session

// NOLINTEND(readability-magic-numbers)
