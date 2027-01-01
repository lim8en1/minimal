#include "minimal/agent/retention_sweeper.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <utility>

#include "minimal/agent/policy.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/tools/tool_output_spill.hpp"

namespace minimal::agent {
namespace {

bool Contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// The spill directory of each purged session (ToolOutputDir is already
// under the project root). Best-effort: a directory that cannot be removed
// (permissions, a vanished project) is logged, and the purge stands -- the
// transcript is what the record no longer has.
void RemoveSpills(const std::vector<session::PurgeTarget>& targets, common::Logger& logger) {
    for (const auto& target : targets) {
        if (target.project_root.empty()) continue;
        const auto dir = tools::ToolOutputDir(target.project_root, target.session_id);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        if (ec) logger.warn("retention: could not remove {}: {}", dir.string(), ec.message());
    }
}

std::vector<std::string> IdsOf(const std::vector<session::PurgeTarget>& targets) {
    std::vector<std::string> ids;
    ids.reserve(targets.size());
    for (const auto& target : targets) ids.push_back(target.session_id);
    return ids;
}

}  // namespace

RetentionSweeper::RetentionSweeper(session::SessionDatabase& db,
                                   config::RetentionSettings retention, Registry registry,
                                   common::Logger& logger, std::chrono::milliseconds interval,
                                   lifetime::PendingTaskService* tasks)
    : db_(db),
      retention_(std::move(retention)),
      registry_(std::move(registry)),
      logger_(logger),
      interval_(interval),
      tasks_(tasks) {}

RetentionSweeper::~RetentionSweeper() { Stop(); }

void RetentionSweeper::Start() {
    std::lock_guard lock(mu_);
    // stopping_ first: once stopped, a Stop's join may be writing thread_.
    if (stopping_ || thread_.joinable()) return;
    wake_ = true;  // the startup sweep
    thread_ = std::thread([this] { ThreadMain(); });
}

void RetentionSweeper::Wake() {
    {
        std::lock_guard lock(mu_);
        wake_ = true;
    }
    cv_.notify_one();
}

void RetentionSweeper::Stop() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    cv_.notify_one();
    std::lock_guard join_lock(join_mu_);
    if (thread_.joinable()) thread_.join();
}

void RetentionSweeper::ThreadMain() {
    std::unique_lock lock(mu_);
    while (!stopping_) {
        cv_.wait_for(lock, interval_, [this] { return wake_ || stopping_; });
        if (stopping_) break;
        wake_ = false;
        lock.unlock();
        {
            // Pending only while the pass runs: the wait above holds nothing.
            // Ended before the pass is counted, so a reader of
            // passes_completed() never sees a finished pass still pending.
            std::unique_ptr<lifetime::PendingTask> task;
            try {
                if (tasks_ != nullptr) task = tasks_->Begin("retention: sweep");
                // A backlog larger than one batch keeps going, one batch at
                // a time, until it is done or the server stops. Asked before
                // every batch, the first too: a task begun once shutdown
                // started is born cancelled, and its pass runs nothing.
                while (task == nullptr || !task->cancel_requested()) {
                    const PruneReport report = Run(PruneRequest{});
                    if (report.purged.size() < kPurgeSessionsPerPass) break;
                    std::lock_guard check(mu_);
                    if (stopping_) break;
                }
            } catch (const std::exception& e) {
                // The store failing a sweep must not take the thread down:
                // the next pass retries, and purges are idempotent.
                logger_.warn("retention sweep failed: {}", e.what());
            }
        }
        passes_.fetch_add(1, std::memory_order_release);
        lock.lock();
    }
}

std::optional<std::int64_t> RetentionSweeper::ExpiresAt(
    const config::RetentionSettings& retention, const std::optional<std::string>& retention_class,
    std::int64_t updated_at_unix_ms) {
    if (!retention_class) return std::nullopt;
    const auto seconds = retention.Seconds(*retention_class);
    if (!seconds) return std::nullopt;
    // Saturating, the multiply and the add: a valid but huge class duration
    // must read as "never", not wrap negative and expire the whole class.
    const std::int64_t span = common::SecondsToMillis(*seconds);
    if (updated_at_unix_ms > 0 &&
        span > std::numeric_limits<std::int64_t>::max() - updated_at_unix_ms) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return updated_at_unix_ms + span;
}

RetentionSweeper::PurgeOutcome RetentionSweeper::PurgeUnit(const std::vector<std::string>& ids,
                                                           std::vector<std::string>& purged) {
    if (ids.empty()) return PurgeOutcome::kGone;
    if (!registry_.try_reserve(ids)) return PurgeOutcome::kLive;
    std::vector<session::PurgeTarget> marked;
    try {
        // Mark first, the whole unit in one transaction: from here every
        // reader sees run records, and a crash before the deletes below is
        // finished by the next pass (FinishUnfinishedPurges), never
        // half-visible -- and a group is never left half purged.
        marked = db_.MarkPruned(ids);
        // Marked is final: nothing reopens these any more, so what plugins
        // keep for them goes too -- told BEFORE the transcripts go, so a
        // crash anywhere past the mark leaves rows FinishUnfinishedPurges
        // still finds, and tells again.
        if (!marked.empty() && registry_.removed) registry_.removed(IdsOf(marked));
        RemoveSpills(marked, logger_);
        db_.PurgeTranscripts(IdsOf(marked));
    } catch (...) {
        registry_.release(ids);
        throw;
    }
    registry_.release(ids);
    if (marked.empty()) return PurgeOutcome::kGone;
    purged = IdsOf(marked);
    return PurgeOutcome::kPurged;
}

void RetentionSweeper::FinishUnfinishedPurges(const std::optional<std::string>& project_root) {
    // Under the claim, as PurgeUnit: a delete of the same row racing this
    // would tell the plugins twice. Claimed row by row -- each one's finish
    // stands alone -- so one held row leaves the rest to finish; a refused
    // one is found again by the next pass. Listed again once claimed: a
    // delete that finished between the listing and the claim already told
    // them. A project-scoped prune finishes its own project's only.
    std::vector<std::string> claimed;
    std::vector<session::PurgeTarget> unfinished;
    std::vector<std::string> ids;
    // One handler for everything past the first reservation: a throw while
    // claiming or listing must not leave a row reserved for good.
    try {
        auto listed = db_.UnfinishedPurges();
        claimed.reserve(listed.size());  // a push past a claim never reallocates
        for (auto& target : listed) {
            if (project_root && target.project_root != *project_root) continue;
            if (registry_.try_reserve({target.session_id})) {
                claimed.push_back(std::move(target.session_id));  // a move: cannot throw
            }
        }
        if (claimed.empty()) return;
        const std::unordered_set<std::string> held(claimed.begin(), claimed.end());
        for (auto& target : db_.UnfinishedPurges()) {
            if (!held.contains(target.session_id)) continue;
            ids.push_back(target.session_id);
            unfinished.push_back(std::move(target));
        }
    } catch (...) {
        registry_.release(claimed);
        throw;
    }
    if (unfinished.empty()) {
        registry_.release(claimed);
        return;
    }
    logger_.info("retention: finishing {} purge(s) an earlier run left half-done",
                 unfinished.size());
    try {
        // Told again -- the pass that marked them may have died before it
        // could -- and told FIRST, as PurgeUnit does: UnfinishedPurges finds
        // only rows that still hold messages, so a crash after the delete
        // would never tell.
        if (registry_.removed) registry_.removed(ids);
        RemoveSpills(unfinished, logger_);
        db_.PurgeTranscripts(ids);
    } catch (...) {
        registry_.release(claimed);
        throw;
    }
    registry_.release(claimed);
}

std::vector<std::string> RetentionSweeper::CloseAbandonedGroups(
    const std::optional<std::string>& project_root, bool dry_run) {
    std::vector<std::string> closed;
    const std::int64_t now = common::NowMillis();
    const std::int64_t idle_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(kAbandonedGroupIdle).count();
    for (const auto& group : db_.ListGroups(project_root, /*include_deleted=*/false)) {
        if (group.status != "running") continue;
        if (now - group.last_activity_unix_ms < idle_ms) continue;
        session::ListSessionsFilter members;
        members.group_id = group.group_id;
        members.include_pruned = true;
        bool live = false;
        for (const auto& member : db_.ListSessions(members)) {
            if (registry_.is_live(member.session_id)) {
                live = true;
                break;
            }
        }
        if (live) continue;
        if (!dry_run) {
            // Deleted meanwhile: nothing was closed, so nothing is reported.
            if (!db_.FinishGroup(group.group_id, "done", "")) continue;
            logger_.info("retention: group {} ({}) idle since {} with nothing live; closed as "
                         "done, its members' retention applies from now",
                         group.name, group.group_id, group.last_activity_unix_ms);
        }
        closed.push_back(group.group_id);
    }
    return closed;
}

PruneReport RetentionSweeper::Run(const PruneRequest& request) {
    std::lock_guard run_lock(run_mu_);
    PruneReport report;
    const std::int64_t now = common::NowMillis();

    if (request.records) {
        // Run records only: rows whose transcript is already gone, each on
        // its own (a run it launched keeps its row, unlinked). Paged by the
        // listing's own cursor, (updated_at, id), written as "<ms>:<id>".
        session::ListSessionsFilter filter;
        filter.project_root = request.project_root;
        filter.include_pruned = true;
        if (!request.after.empty()) {
            // Exactly what the page before wrote: digits, ':', an id. Any
            // other shape would read as a cursor before every row -- an
            // empty page, and a prune that says it is done.
            const auto colon = request.after.find(':');
            std::int64_t at = -1;
            bool parsed = colon != std::string::npos && colon != 0 &&
                          colon + 1 < request.after.size() &&
                          std::isdigit(static_cast<unsigned char>(request.after.front()));
            if (parsed) {
                const char* end = request.after.data() + colon;
                const auto [ptr, ec] = std::from_chars(request.after.data(), end, at);
                parsed = ec == std::errc{} && ptr == end;
            }
            if (!parsed) throw std::invalid_argument("not a page token of this prune");
            filter.before_updated_at = at;
            filter.before_id = request.after.substr(colon + 1);
        }
        // One probe row past the page: whether more remain is the store's
        // answer. Always a page: no page size is the automatic batch, as
        // the purge pass bounds itself, never every row at once.
        const std::size_t page =
            request.page_size > 0 ? request.page_size : kPurgeSessionsPerPass;
        filter.limit = static_cast<int>(page) + 1;
        auto rows = db_.ListSessions(filter);
        if (rows.size() > page) {
            rows.resize(page);
            report.next = std::to_string(rows.back().updated_at_unix_ms) + ":" +
                          rows.back().session_id;
        }
        for (const auto& row : rows) {
            if (!row.pruned_at_unix_ms) continue;
            if (request.older_than_seconds &&
                now - row.updated_at_unix_ms < common::SecondsToMillis(*request.older_than_seconds)) {
                continue;
            }
            if (!request.agent_presets.empty() && !Contains(request.agent_presets, row.agent_preset)) {
                continue;
            }
            if (!request.classes.empty() &&
                !Contains(request.classes,
                          row.retention_class.value_or(std::string(config::kRetentionKeep)))) {
                continue;
            }
            if (!request.dry_run) {
                const std::vector<std::string> ids{row.session_id};
                if (!registry_.try_reserve(ids)) {
                    report.skipped_live.push_back(row.session_id);
                    continue;
                }
                try {
                    db_.DeleteSessions(ids);
                    // Under the claim, as PurgeUnit tells: released first, a
                    // resume could reopen the id before the news lands on it.
                    if (registry_.removed) registry_.removed(ids);
                } catch (...) {
                    registry_.release(ids);
                    throw;
                }
                registry_.release(ids);
            }
            report.deleted.push_back(row.session_id);
        }
        return report;
    }

    // Once per prune, not per page: a later page would only repeat them.
    const bool first_page = request.after.empty();
    if (!request.dry_run && first_page) FinishUnfinishedPurges(request.project_root);
    // The request's project only: a project-scoped prune touches no other.
    if (first_page) {
        report.closed_groups = CloseAbandonedGroups(request.project_root, request.dry_run);
    }

    // Which candidates have expired, by the request's rule.
    const bool keep_allowed = Contains(request.classes, std::string(config::kRetentionKeep));
    const auto expired = [&](const session::RetentionCandidate& c) {
        if (request.project_root && c.project_root != *request.project_root) return false;
        if (!request.agent_presets.empty() && !Contains(request.agent_presets, c.agent_preset)) {
            return false;
        }
        const std::string cls = c.retention_class.value_or(std::string(config::kRetentionKeep));
        if (!request.classes.empty() && !Contains(request.classes, cls)) return false;
        if (cls == config::kRetentionKeep && !keep_allowed) return false;
        if (request.older_than_seconds) {
            return now - c.updated_at_unix_ms >= common::SecondsToMillis(*request.older_than_seconds);
        }
        // Class 0 expires the moment nothing in it is live, whatever the
        // clock says: the store's timestamps run up to a few ms AHEAD of the
        // wall clock (they are kept strictly increasing), and "ended" must
        // not wait on that drift.
        //
        // Except a row still being born: the store mints the row before the
        // registry publishes its session, so a fresh, empty row may be one
        // a client is creating right now -- purged, its start would fail.
        if (c.retention_class && retention_.Seconds(*c.retention_class) == 0) {
            const std::int64_t grace_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(kRetentionNewRowGrace)
                    .count();
            return c.message_count > 0 || now - c.created_at_unix_ms >= grace_ms;
        }
        const auto at = ExpiresAt(retention_, c.retention_class, c.updated_at_unix_ms);
        return at && now >= *at;
    };

    // Units: a root alone, or every member of a group -- purged together or
    // not at all, never split by the batch cap or a live member.
    std::vector<std::vector<std::string>> units;
    std::vector<std::string> due;  // every root in a unit, for the mass-expiry log
    std::map<std::string, std::vector<const session::RetentionCandidate*>> groups;
    // The class clocks in SQL, a superset of what expired() takes: a pass
    // copies out what is due, not every live row. Class 0 is due whatever
    // its clock (the rule above); --older-than reads every row.
    std::optional<std::map<std::string, std::int64_t>> due_before;
    if (!request.older_than_seconds) {
        due_before.emplace();
        for (const auto& [name, seconds] : retention_.classes) {
            (*due_before)[name] = seconds == 0
                                      ? std::numeric_limits<std::int64_t>::max()
                                      : now - common::SecondsToMillis(seconds);
        }
    }
    const auto candidates = db_.ListRetentionCandidates(keep_allowed, due_before);
    for (const auto& candidate : candidates) {
        if (candidate.group_id) {
            groups[*candidate.group_id].push_back(&candidate);
        } else if (expired(candidate)) {
            units.push_back({candidate.session_id});
            due.push_back(candidate.session_id);
        }
    }
    // A group goes as a unit: finished, and every member expired. Its status
    // came with its members' rows (one query, not a GetGroup per group);
    // none means no group row. A dry run closed nothing, so the groups a real
    // run would close count as finished here, as they would be by now.
    std::unordered_set<std::string> closing;
    if (request.dry_run) {
        const auto ids = first_page ? report.closed_groups
                                    : CloseAbandonedGroups(request.project_root, /*dry_run=*/true);
        closing.insert(ids.begin(), ids.end());
    }
    for (const auto& [group_id, members] : groups) {
        const auto& status = members.front()->group_status;
        if (!status || (*status == "running" && !closing.contains(group_id))) continue;
        if (!std::all_of(members.begin(), members.end(),
                         [&](const auto* member) { return expired(*member); })) {
            continue;
        }
        std::vector<std::string> unit;
        for (const auto* member : members) unit.push_back(member->session_id);
        due.insert(due.end(), unit.begin(), unit.end());
        units.push_back(std::move(unit));
    }

    // The guard against a class edit expiring a backlog at once: say so.
    if (due.size() > kRetentionMassExpiryLogThreshold && !request.dry_run &&
        !request.older_than_seconds && first_page) {
        // A set: this runs on exactly the backlog it warns of.
        const std::unordered_set<std::string> due_ids(due.begin(), due.end());
        std::map<std::string, std::size_t> by_class;
        for (const auto& candidate : candidates) {
            if (due_ids.contains(candidate.session_id)) {
                ++by_class[candidate.retention_class.value_or("?")];
            }
        }
        std::string detail;
        for (const auto& [cls, count] : by_class) {
            detail += (detail.empty() ? "" : ", ") + cls + " " + std::to_string(count);
        }
        logger_.warn("retention: {} sessions expired in one pass ({}); if a "
                     "sessions.retention_classes edit did this, `minimal sessions prune "
                     "--dry-run` previews a change before it applies",
                     due.size(), detail);
    }

    // A page: units in a stable order (each keyed by its least id, unique
    // across units), those after the cursor, up to page_size of them.
    if (request.page_size > 0) {
        for (auto& unit : units) std::sort(unit.begin(), unit.end());
        std::sort(units.begin(), units.end(),
                  [](const auto& a, const auto& b) { return a.front() < b.front(); });
        if (!request.after.empty()) {
            std::erase_if(units, [&](const auto& unit) { return unit.front() <= request.after; });
        }
        if (units.size() > request.page_size) {
            units.resize(request.page_size);
            report.next = units.back().front();
        }
    }
    for (const auto& unit : units) {
        if (request.page_size == 0 && report.purged.size() >= kPurgeSessionsPerPass) break;
        if (std::any_of(unit.begin(), unit.end(),
                        [this](const std::string& id) { return registry_.is_live(id); })) {
            report.skipped_live.insert(report.skipped_live.end(), unit.begin(), unit.end());
            continue;
        }
        if (request.dry_run) {
            report.purged.insert(report.purged.end(), unit.begin(), unit.end());
            continue;
        }
        std::vector<std::string> marked;
        switch (PurgeUnit(unit, marked)) {
            case PurgeOutcome::kPurged:
                // What was marked, not the whole unit: a member deleted
                // meanwhile was not purged.
                report.purged.insert(report.purged.end(), marked.begin(), marked.end());
                break;
            case PurgeOutcome::kLive:
                report.skipped_live.insert(report.skipped_live.end(), unit.begin(), unit.end());
                break;
            case PurgeOutcome::kGone:
                break;  // deleted meanwhile: nothing was purged, nothing to report
        }
    }
    if (!request.dry_run && !report.purged.empty()) {
        logger_.info("retention: purged {} session(s) to run records", report.purged.size());
    }
    return report;
}

}  // namespace minimal::agent
