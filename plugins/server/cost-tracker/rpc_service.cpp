#include "rpc_service.hpp"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "commit_read.hpp"
#include "cost_command.hpp"
#include "policy.hpp"
#include "minimal/common/logger.hpp"
#include "rates_fetch.hpp"

namespace minimal::cost_tracker {

namespace {

// Every method that reads the history refuses without storage: an empty
// answer would read as "nothing spent".
constexpr const char* kNoStorage =
    "cost history is unavailable: the host does not provide plugin storage";

}  // namespace

namespace {

nlohmann::json ParsePayload(std::string_view json_payload, bool& ok, std::string& error) {
    nlohmann::json payload = nlohmann::json::object();
    if (!json_payload.empty()) {
        try {
            payload = nlohmann::json::parse(json_payload);
        } catch (const std::exception& err) {
            ok = false;
            error = std::string("payload is not valid JSON: ") + err.what();
            return payload;
        }
    }
    if (!payload.is_object()) {
        ok = false;
        error = "payload must be a JSON object";
    }
    return payload;
}

// The optional "project" member of list and spend: nullopt when absent or
// null (unscoped); `error` set, and nullopt, when it cannot scope a report.
std::optional<std::string> ParseProject(const nlohmann::json& payload, std::string& error) {
    const auto it = payload.find("project");
    if (it == payload.end() || it->is_null()) return std::nullopt;
    if (!it->is_string()) {
        error = "\"project\" is a directory path string";
        return std::nullopt;
    }
    std::string root = it->get<std::string>();
    if (auto problem = ProjectRootError(root); !problem.empty()) {
        error = "\"project\": " + problem;
        return std::nullopt;
    }
    return root;
}

}  // namespace

nlohmann::json ModelsAsJson(const SessionTotals& totals) {
    nlohmann::json models = nlohmann::json::array();
    for (const auto& model : totals.models) {
        models.push_back({
            {"model", model.model},
            {"turns", model.turns},
            {"input_tokens", model.input_tokens},
            {"output_tokens", model.output_tokens},
            {"cache_read_tokens", model.cache_read_tokens},
            {"cache_write_tokens", model.cache_write_tokens},
            {"unpriced_turns", model.unpriced_turns},
            {"partial_turns", model.partial_turns},
            {"cost", model.cost},
            {"cost_known", model.cost_known},
        });
    }
    return models;
}

// One bucket's (or the window's) figures: the totals body's fields, plus the
// token sums across models so a client need not add them up.
nlohmann::json SpendTotalsAsJson(const SessionTotals& totals) {
    std::int64_t input = 0;
    std::int64_t output = 0;
    std::int64_t cache_read = 0;
    std::int64_t cache_write = 0;
    for (const auto& model : totals.models) {
        input += model.input_tokens;
        output += model.output_tokens;
        cache_read += model.cache_read_tokens;
        cache_write += model.cache_write_tokens;
    }
    return nlohmann::json{
        {"turns", totals.total_turns},
        {"unpriced_turns", totals.unpriced_turns},
        {"partial_turns", totals.partial_turns},
        {"cost", totals.total_cost},
        {"cost_known", totals.total_cost_known},
        {"input_tokens", input},
        {"output_tokens", output},
        {"cache_read_tokens", cache_read},
        {"cache_write_tokens", cache_write},
        {"models", ModelsAsJson(totals)},
    };
}

nlohmann::json SpendBucketAsJson(const SpendBucket& bucket) {
    nlohmann::json body = SpendTotalsAsJson(bucket.totals);
    body["start"] = bucket.bounds.start_unix_ms;
    body["end"] = bucket.bounds.end_unix_ms;
    body["label"] = bucket.bounds.label;
    return body;
}

nlohmann::json SpendAsJson(const SpendReport& report) {
    nlohmann::json buckets = nlohmann::json::array();
    for (const auto& bucket : report.buckets) buckets.push_back(SpendBucketAsJson(bucket));
    nlohmann::json current = nlohmann::json::object();
    for (const auto& [period, bucket] : report.current) {
        current[SpendPeriodName(period)] = SpendBucketAsJson(bucket);
    }
    return nlohmann::json{
        {"by", SpendPeriodName(report.period)},
        {"currency", "USD"},
        {"buckets", std::move(buckets)},
        {"total", SpendTotalsAsJson(report.window)},
        {"current", std::move(current)},
        {"skipped_sessions", report.skipped_sessions},
        {"project", report.project},
        {"unplaced_sessions", report.unplaced_sessions},
    };
}

nlohmann::json TotalsAsJson(const SessionTotals& totals) {
    nlohmann::json models = ModelsAsJson(totals);
    // Structured costs carry no formatting: the client decides how to render
    // dollars (locale, precision). `currency` names the unit; the "+"-marker
    // of the text path becomes the cost_known flags here.
    return nlohmann::json{
        {"session_id", totals.session_id},
        {"parent_session_id", totals.parent_session_id},
        {"turns", totals.total_turns},
        {"unpriced_turns", totals.unpriced_turns},
        {"partial_turns", totals.partial_turns},
        {"total_cost", totals.total_cost},
        {"total_cost_known", totals.total_cost_known},
        {"currency", "USD"},
        {"models", std::move(models)},
    };
}

std::string TotalsToJson(const SessionTotals& totals) { return TotalsAsJson(totals).dump(); }

std::optional<nlohmann::json> CostRpcService::SubtreeTotals(const std::string& session_id) {
    return std::move(SubtreeTotalsMany({session_id}).front());
}

std::vector<std::optional<nlohmann::json>> CostRpcService::SubtreeTotalsMany(
    const std::vector<std::string>& session_ids) {
    // Each id's WHOLE SUBAGENT SUBTREE, not just its own blob: a subagent's
    // turns are recorded under the child session's id (its parent rides
    // along in the blob), so a status line that asked only for the focused
    // session would never see what its subagents spend -- the operator's
    // bill is the family's. The index names the subtrees; only their
    // members' blobs are loaded. Named BEFORE the commit lock: the index's
    // first use builds it from the whole store, which a commit must not wait
    // on (budget_gate.cpp, the same rule).
    std::vector<std::vector<std::string>> subtrees;
    subtrees.reserve(session_ids.size());
    std::vector<std::string> members;
    std::unordered_set<std::string> named;
    for (const auto& session_id : session_ids) {
        subtrees.push_back(index_.Subtree(session_id));
        for (const auto& id : subtrees.back()) {
            if (named.insert(id).second) members.push_back(id);
        }
    }

    // The stored histories are read and folded BEFORE the commit lock too
    // (commit_read.hpp): a long history is many chunks, and the observer's
    // commit must not wait on them. Each member's fold is remembered until
    // its history or the rates change (FoldStored), so a push per round
    // re-reads only what that round's commit wrote.
    const std::uint64_t rates_generation = rates_.generation();
    const auto resolver = rates_.Resolver();
    RateMemo rate(resolver);
    StoredMembers stored;
    const auto fold_stored = [&] { stored = FoldStored(members, rate, rates_generation); };
    // Every member's in-flight rounds, read with the stored side's moment:
    // a turn committing (store append, then its rounds cleared) is counted
    // on one side, never on both.
    std::unordered_map<std::string, std::vector<TurnRecord>> live;
    {
        const auto view = ReadThenLockCommits(store_, in_flight_, fold_stored);
        if (!view.stored_current) fold_stored();
        for (const auto& id : members) {
            auto records = in_flight_.Records(id);
            if (!records.empty()) live.emplace(id, std::move(records));
        }
    }
    // A member's rounds folded once, like its history.
    std::unordered_map<std::string, SessionTotals> live_totals;
    for (const auto& [id, records] : live) {
        TotalsAccumulator fold;
        for (const auto& record : records) {
            fold.Add(record, record.usage.usage_reported ? rate(record.provider, record.model)
                                                         : std::nullopt);
        }
        live_totals.emplace(id, fold.Finish());
    }

    std::vector<std::optional<nlohmann::json>> bodies;
    bodies.reserve(session_ids.size());
    for (std::size_t i = 0; i < session_ids.size(); ++i) {
        const std::string& session_id = session_ids[i];
        TotalsAccumulator sum;
        std::string parent_session_id;
        bool in_flight = false;
        int skipped = 0;
        for (const auto& id : subtrees[i]) {
            if (const auto& member = stored.at(id)) {
                if (id == session_id) parent_session_id = member->parent_session_id;
                sum.Merge(member->totals);
            } else {
                ++skipped;
            }
            if (const auto it = live_totals.find(id); it != live_totals.end()) {
                in_flight = true;
                sum.Merge(it->second);
            }
        }
        // Not stored yet (a first turn still running) or unreadable: the
        // index still knows the edge the observer noted.
        if (parent_session_id.empty()) {
            const auto ancestors = index_.Ancestors(session_id);
            if (!ancestors.empty()) parent_session_id = ancestors.front();
        }
        SessionTotals totals = sum.Finish(session_id, parent_session_id);
        // What could not be read is not $0: the figure is a floor.
        if (skipped > 0) totals.total_cost_known = false;
        // Nothing stored and nothing running: a fresh session mid-first-turn
        // has live rounds and NO stored blob yet, and still answers.
        if (totals.total_turns == 0) {
            if (skipped == 0) {
                bodies.emplace_back(std::nullopt);
                continue;
            }
            // Nothing readable, but something unread: not "nothing recorded".
            // No "turns", so no reader takes it for a session that spent
            // nothing (rpc_service.hpp, "totals").
            bodies.emplace_back(nlohmann::json{{"session_id", session_id},
                                               {"parent_session_id", parent_session_id},
                                               {"skipped_sessions", skipped}});
            continue;
        }
        nlohmann::json body = TotalsAsJson(totals);
        body["includes_subagents"] = subtrees[i].size() > 1;
        body["in_flight"] = in_flight;
        body["skipped_sessions"] = skipped;
        bodies.emplace_back(std::move(body));
    }
    return bodies;
}

CostRpcService::StoredMembers CostRpcService::FoldStored(const std::vector<std::string>& members,
                                                         RateMemo& rate,
                                                         std::uint64_t rates_generation) {
    StoredMembers stored;
    for (const auto& id : members) {
        // Stamped BEFORE the load: a write racing it leaves the fold under
        // the older stamp, which the next call finds moved.
        const std::uint64_t written = store_.session_generation(id);
        {
            const std::lock_guard<std::mutex> lock(folds_mtx_);
            if (const auto it = folds_.find(id); it != folds_.end() &&
                                                 it->second.session_generation == written &&
                                                 it->second.rates_generation == rates_generation) {
                stored.emplace(id, it->second.member);
                continue;
            }
        }
        SessionHistory history;
        try {
            history = store_.Load(id);
        } catch (const std::exception& error) {
            // One corrupt blob loses one session's share of the subtotal, not
            // the whole answer -- the same skip rule the "list" path follows.
            // Remembered like a fold: read (and logged) again only once the
            // session is written.
            minimal::common::DefaultLogger().warn(
                "cost-tracker: skipping unreadable cost history for session {}: {}", id,
                error.what());
            Remember(id, FoldMemo{written, rates_generation, std::nullopt});
            stored.emplace(id, std::nullopt);
            continue;
        }
        TotalsAccumulator fold;
        for (const auto& turn : history.turns) {
            fold.Add(turn, turn.usage.usage_reported ? rate(turn.provider, turn.model)
                                                     : std::nullopt);
        }
        StoredMember member{std::move(history.parent_session_id), fold.Finish()};
        Remember(id, FoldMemo{written, rates_generation, member});
        stored.emplace(id, std::move(member));
    }
    return stored;
}

void CostRpcService::Remember(const std::string& id, FoldMemo memo) {
    const std::lock_guard<std::mutex> lock(folds_mtx_);
    // Full: one entry goes for each new one, so a call over more sessions
    // than the bound keeps most of what it just read.
    if (folds_.size() >= kMaxRememberedFolds && !folds_.contains(id)) {
        folds_.erase(folds_.begin());
    }
    folds_.insert_or_assign(id, std::move(memo));
}

plugins::PluginRpcHandler::Reply CostRpcService::GroupTotals(const nlohmann::json& group) {
    Reply reply;
    if (!group.is_string() || group.get<std::string>().empty()) {
        reply.ok = false;
        reply.error = "\"group\" is a run group's id";
        return reply;
    }
    const std::string group_id = group.get<std::string>();
    if (!store_.available()) {
        reply.ok = false;
        reply.error = kNoStorage;
        return reply;
    }
    if (!groups_.available()) {
        reply.ok = false;
        reply.error = "this server cannot list run groups";
        return reply;
    }
    const auto members = groups_.members(group_id);
    if (!members) {
        reply.ok = false;
        reply.error = "no run group " + group_id + " (or its members cannot be listed)";
        return reply;
    }
    try {
        const auto spend =
            CollectGroupSpend(group_id, *members, store_, in_flight_, index_,
                              rates_.Resolver());
        reply.payload = GroupSpendAsJson(spend).dump();
    } catch (const std::exception& error) {
        reply.ok = false;
        reply.error = error.what();
    }
    return reply;
}

plugins::PluginRpcHandler::Reply CostRpcService::ManyTotals(const nlohmann::json& payload) {
    Reply reply;
    const auto refuse = [&reply](std::string why) {
        reply.ok = false;
        reply.error = std::move(why);
        return reply;
    };
    const auto ids = payload.find("session_ids");
    if (ids == payload.end() || !ids->is_array()) {
        return refuse("totals_many requires a \"session_ids\" array");
    }
    if (ids->size() > kMaxTotalsManySessions) {
        return refuse("totals_many takes at most " + std::to_string(kMaxTotalsManySessions) +
                      " session ids a call, not " + std::to_string(ids->size()));
    }
    // Every id checked before any is answered: a bad one refuses the call
    // whole, by its place in the list.
    std::vector<std::string> wanted;
    wanted.reserve(ids->size());
    for (std::size_t i = 0; i < ids->size(); ++i) {
        const auto& id = (*ids)[i];
        if (!id.is_string()) {
            return refuse("\"session_ids\"[" + std::to_string(i) + "] is not a string");
        }
        if (id.get<std::string>().empty()) {
            return refuse("\"session_ids\"[" + std::to_string(i) + "] is empty");
        }
        wanted.push_back(id.get<std::string>());
    }
    // An empty answer would read as "nothing spent" for every row.
    if (!store_.available()) {
        return refuse(kNoStorage);
    }
    // A session with nothing recorded is left out, not refused: a list of
    // rows asks for every row, and most of a history may never have spent.
    // One pass for the whole call: the ids' subtrees overlap (a parent's
    // holds its children's), and every answer reads the same moment.
    nlohmann::json totals = nlohmann::json::object();
    try {
        std::vector<std::string> unique;
        std::unordered_set<std::string> named;
        for (const auto& session_id : wanted) {
            if (named.insert(session_id).second) unique.push_back(session_id);
        }
        auto bodies = SubtreeTotalsMany(unique);
        for (std::size_t i = 0; i < unique.size(); ++i) {
            if (bodies[i]) totals[unique[i]] = std::move(*bodies[i]);
        }
    } catch (const std::exception& error) {
        return refuse(error.what());
    }
    reply.payload = nlohmann::json{{"totals", std::move(totals)}}.dump();
    return reply;
}

plugins::PluginRpcHandler::Reply CostRpcService::Handle(const std::string& method,
                                                        std::string_view json_payload) {
    Reply reply;
    bool payload_ok = true;
    std::string payload_error;
    const nlohmann::json payload = ParsePayload(json_payload, payload_ok, payload_error);
    if (!payload_ok) {
        reply.ok = false;
        reply.error = payload_error;
        return reply;
    }

    if (method == "totals") {
        const auto group = payload.find("group");
        if (group != payload.end()) {
            if (payload.contains("session_id")) {
                reply.ok = false;
                reply.error = "totals takes \"session_id\" or \"group\", not both";
                return reply;
            }
            return GroupTotals(*group);
        }
        const auto it = payload.find("session_id");
        if (it == payload.end() || !it->is_string() || it->get<std::string>().empty()) {
            reply.ok = false;
            reply.error = "totals requires a non-empty \"session_id\" string";
            return reply;
        }
        const std::string session_id = it->get<std::string>();
        if (!store_.available()) {
            reply.ok = false;
            reply.error = kNoStorage;
            return reply;
        }
        try {
            auto body = SubtreeTotals(session_id);
            if (!body.has_value()) {
                reply.ok = false;
                reply.error = "no recorded cost for session " + session_id;
                return reply;
            }
            if (!body->contains("turns")) {
                reply.ok = false;
                reply.error = "the cost history of session " + session_id +
                              " cannot be read (" +
                              std::to_string(body->at("skipped_sessions").get<int>()) +
                              " unreadable session(s); the server log names them)";
                return reply;
            }
            reply.payload = body->dump();
        } catch (const std::exception& error) {
            reply.ok = false;
            reply.error = error.what();
        }
        return reply;
    }

    if (method == "totals_many") return ManyTotals(payload);

    // list and spend only: no other method reads the member, so none fails
    // on it.
    std::optional<ProjectScope> scope;
    if (method == "list" || method == "spend") {
        if (!store_.available()) {
            reply.ok = false;
            reply.error = kNoStorage;
            return reply;
        }
        std::string project_error;
        const auto project = ParseProject(payload, project_error);
        if (!project_error.empty()) {
            reply.ok = false;
            reply.error = project_error;
            return reply;
        }
        if (project) scope.emplace(*project, stored_projects_);
    }

    if (method == "list") {
        // The try lives INSIDE the loop: one corrupt blob used to abort the
        // whole listing, while the /cost all text path skips per-session --
        // the RPC surface now follows the same rule. Skips are logged; the
        // response shape carries no error channel for a partial listing.
        // Listing the store and encoding the answer can fail too (a storage
        // error): refused, like every other method, never escaping as an
        // internal error.
        try {
            nlohmann::json sessions = nlohmann::json::array();
            for (const auto& session_id : store_.SessionIds()) {
                const auto unreadable = [&session_id](const std::exception& error) {
                    minimal::common::DefaultLogger().warn(
                        "cost-tracker: skipping unreadable cost history for session {}: {}",
                        session_id, error.what());
                };
                // Scoped: the head alone places the session, and one out of
                // scope is never decoded whole.
                if (scope) {
                    SessionHistory fields;
                    try {
                        fields = store_.LoadFields(session_id);
                    } catch (const std::exception& error) {
                        unreadable(error);
                        continue;
                    }
                    if (!scope->Contains(session_id, fields)) continue;
                }
                SessionHistory history;
                try {
                    history = store_.Load(session_id);
                } catch (const std::exception& error) {
                    unreadable(error);
                    continue;
                }
                sessions.push_back(TotalsAsJson(Aggregate(
                    session_id, history.parent_session_id, history.turns, rates_.Resolver())));
            }
            nlohmann::json body{{"sessions", std::move(sessions)}};
            // Under a scope: older histories the session database could not
            // place are missing from the list, and the caller is told how many.
            if (scope) body["unplaced_sessions"] = scope->unplaced();
            reply.payload = body.dump();
        } catch (const std::exception& error) {
            reply.ok = false;
            reply.error = error.what();
        }
        return reply;
    }

    if (method == "spend") {
        const auto by = payload.find("by");
        const auto period = by != payload.end() && by->is_string()
                                ? ParseSpendPeriod(by->get<std::string>())
                                : std::nullopt;
        if (!period) {
            reply.ok = false;
            reply.error = "spend requires \"by\": \"hour\", \"day\", \"week\" or \"month\"";
            return reply;
        }
        int count = DefaultSpendBuckets(*period);
        if (const auto last = payload.find("last"); last != payload.end()) {
            const std::string problem = last->is_number_integer()
                                            ? SpendCountError(last->get<std::int64_t>())
                                            : SpendCountError(0);
            if (!problem.empty()) {
                reply.ok = false;
                reply.error = "\"last\": " + problem;
                return reply;
            }
            count = static_cast<int>(last->get<std::int64_t>());
        }
        bool text = false;
        if (const auto format = payload.find("format"); format != payload.end()) {
            if (!format->is_string() || (*format != "json" && *format != "text")) {
                reply.ok = false;
                reply.error = "\"format\" is \"json\" or \"text\"";
                return reply;
            }
            text = *format == "text";
        }
        try {
            const auto report = spend_cache_.Get(store_, rates_, *period, count, clock_,
                                                 scope ? &*scope : nullptr);
            reply.payload = text ? FormatSpend(report) : SpendAsJson(report).dump();
        } catch (const std::exception& error) {
            reply.ok = false;
            reply.error = error.what();
        }
        return reply;
    }

    if (method == "refresh_rates") {
        // One at a time: a second caller would download and write the same
        // snapshots beside the first, tying up another handler thread.
        const std::unique_lock<std::mutex> single(refresh_mtx_, std::try_to_lock);
        if (!single.owns_lock()) {
            reply.ok = false;
            reply.error = "a rates refresh is already running; try again when it is done";
            return reply;
        }
        const auto outcome = FetchAndUpdateRates(settings_, store_, rates_);
        if (!outcome.ok) {
            reply.ok = false;
            reply.error = outcome.error;
            return reply;
        }
        nlohmann::json sources = nlohmann::json::array();
        for (const auto& source : outcome.sources) {
            nlohmann::json entry{{"name", source.name}, {"updated", source.updated}};
            if (!source.error.empty()) entry["error"] = source.error;
            sources.push_back(std::move(entry));
        }
        reply.payload = nlohmann::json{{"updated", outcome.updated},
                                       {"sources", std::move(sources)},
                                       {"fetched_at", outcome.fetched_at},
                                       {"warning", outcome.warning}}
                            .dump();
        return reply;
    }

    reply.ok = false;
    reply.error = "unknown method '" + method + "' (known: totals, totals_many, list, spend, refresh_rates)";
    return reply;
}

}  // namespace minimal::cost_tracker
