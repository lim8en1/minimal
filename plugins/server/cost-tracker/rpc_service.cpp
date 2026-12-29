#include "rpc_service.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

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
    // The requested session's WHOLE SUBAGENT SUBTREE, not just its own blob:
    // a subagent's turns are recorded under the child session's id (its
    // parent rides along in the blob), so a status line that asked only for
    // the focused session would never see what its subagents spend -- the
    // operator's bill is the family's. The index names the subtree; only its
    // members' blobs are loaded. Named BEFORE the commit lock: the index's
    // first use builds it from the whole store, which a commit must not wait
    // on (budget_gate.cpp, the same rule).
    const std::vector<std::string> subtree = index_.Subtree(session_id);
    // Held across the reads: a turn committing (store append, then its
    // rounds cleared) is counted on one side, never on both.
    const auto commit = in_flight_.LockCommits();
    return SubtreeBody(session_id, subtree, nullptr);
}

std::optional<nlohmann::json> CostRpcService::SubtreeBody(const std::string& session_id,
                                                          const std::vector<std::string>& subtree,
                                                          HistoryCache* loaded) {
    // Stored turns plus every member's in-flight provisional rounds (a fresh
    // session mid-first-turn has a live total and NO stored blob yet -- the
    // live rows must not be dropped for that).
    std::vector<TurnRecord> turns;
    std::string parent_session_id;
    bool in_flight = false;
    for (const auto& id : subtree) {
        // One call over many ids (totals_many) loads a blob once, however
        // many of the ids' subtrees hold it; a blob that failed is skipped
        // for each of them.
        const SessionHistory* history = nullptr;
        SessionHistory own;
        if (loaded != nullptr) {
            if (const auto it = loaded->find(id); it != loaded->end()) {
                history = it->second ? &*it->second : nullptr;
            } else {
                auto& slot = (*loaded)[id];
                slot = LoadOrSkip(id);
                history = slot ? &*slot : nullptr;
            }
        } else if (auto read = LoadOrSkip(id)) {
            own = std::move(*read);
            history = &own;
        }
        if (history != nullptr) {
            if (id == session_id) parent_session_id = history->parent_session_id;
            turns.insert(turns.end(), history->turns.begin(), history->turns.end());
        }
        auto live = in_flight_.Records(id);
        if (!live.empty()) in_flight = true;
        turns.insert(turns.end(), std::make_move_iterator(live.begin()),
                     std::make_move_iterator(live.end()));
    }
    if (turns.empty()) return std::nullopt;

    const auto totals = Aggregate(session_id, parent_session_id, turns,
                                  rates_.Resolver());
    nlohmann::json body = TotalsAsJson(totals);
    body["includes_subagents"] = subtree.size() > 1;
    body["in_flight"] = in_flight;
    return body;
}

std::optional<SessionHistory> CostRpcService::LoadOrSkip(const std::string& session_id) {
    try {
        return store_.Load(session_id);
    } catch (const std::exception& error) {
        // One corrupt blob loses one session's share of the subtotal, not
        // the whole answer -- the same skip rule the "list" path follows.
        minimal::common::DefaultLogger().warn(
            "cost-tracker: skipping unreadable cost history for session {}: {}", session_id,
            error.what());
        return std::nullopt;
    }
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
    // One commit lock and one load per blob for the whole call: the ids'
    // subtrees overlap (a parent's holds its children's), and every answer
    // reads the same moment.
    nlohmann::json totals = nlohmann::json::object();
    try {
        // The subtrees first, outside the commit lock (SubtreeTotals says
        // why), each id once.
        std::vector<std::pair<std::string, std::vector<std::string>>> subtrees;
        std::unordered_set<std::string> named;
        for (const auto& session_id : wanted) {
            if (named.insert(session_id).second) {
                subtrees.emplace_back(session_id, index_.Subtree(session_id));
            }
        }
        HistoryCache loaded;
        const auto commit = in_flight_.LockCommits();
        for (const auto& [session_id, subtree] : subtrees) {
            if (auto body = SubtreeBody(session_id, subtree, &loaded)) {
                totals[session_id] = std::move(*body);
            }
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
                SessionHistory history;
                try {
                    history = store_.Load(session_id);
                } catch (const std::exception& error) {
                    minimal::common::DefaultLogger().warn(
                        "cost-tracker: skipping unreadable cost history for session {}: {}",
                        session_id, error.what());
                    continue;
                }
                if (scope && !scope->Contains(session_id, history)) continue;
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
