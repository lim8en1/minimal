#include "group_spend.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "commit_read.hpp"
#include "cost_command.hpp"
#include "minimal/common/logger.hpp"
#include "rpc_service.hpp"

namespace minimal::cost_tracker {
namespace {

agent::SessionSupportService* FindSupport(const plugins::ServiceRegistry* services) {
    return static_cast<agent::SessionSupportService*>(
        services->Find(agent::kSessionSupportServiceName));
}

}  // namespace

GroupDirectory SessionSupportGroups(const plugins::ServiceRegistry* services) {
    if (services == nullptr) return {};
    GroupDirectory directory;
    directory.present = [services] { return FindSupport(services) != nullptr; };
    directory.group_of =
        [services](const std::string& session_id) -> std::optional<agent::SessionGroupInfo> {
        auto* support = FindSupport(services);
        if (support == nullptr) return std::nullopt;
        auto lookup = support->GroupOfSession(session_id);
        // An unread group is no answer: "in no group" would report and gate
        // the session as ungrouped.
        if (lookup.failed) throw std::runtime_error("the session's run group could not be read");
        return std::move(lookup.group);
    };
    directory.members =
        [services](const std::string& group_id) -> std::optional<std::vector<std::string>> {
        auto* support = FindSupport(services);
        if (support == nullptr) return std::nullopt;
        return support->GroupMembers(group_id);
    };
    return directory;
}

std::string RootOf(SessionIndex& index, const std::string& session_id) {
    const auto ancestors = index.Ancestors(session_id);
    return ancestors.empty() ? session_id : ancestors.back();
}

GroupSpend CollectGroupSpend(const std::string& group_id, const std::vector<std::string>& members,
                             const CostStore& store, const InFlightUsage& in_flight,
                             SessionIndex& index, const RateResolver& resolve) {
    GroupSpend spend;
    spend.group_id = group_id;
    // The subtrees first: the index may build itself from the store, which
    // must not happen under the commit lock the observer takes per turn.
    std::vector<std::vector<std::string>> subtrees;
    subtrees.reserve(members.size());
    std::vector<std::string> ids;
    std::unordered_set<std::string> named;
    for (const auto& member : members) {
        subtrees.push_back(index.Subtree(member));
        for (const auto& id : subtrees.back()) {
            if (named.insert(id).second) ids.push_back(id);
        }
    }

    // Each history read once, outside the commit lock (commit_read.hpp);
    // the rounds in flight under it, at the stored side's moment. A read
    // again (a write raced the last) reads only the histories written since:
    // stamped before each load, an unchanged stamp is an unchanged history.
    struct Stored {
        std::uint64_t written = 0;  // CostStore::session_generation at the load
        bool readable = false;
        std::vector<TurnRecord> turns;
        std::string error;  // why, when not readable
    };
    std::unordered_map<std::string, Stored> stored;
    const auto read_stored = [&] {
        for (const auto& id : ids) {
            const std::uint64_t written = store.session_generation(id);
            if (const auto it = stored.find(id); it != stored.end() && it->second.written == written) {
                continue;
            }
            Stored entry;
            entry.written = written;
            try {
                entry.turns = store.Load(id).turns;
                entry.readable = true;
            } catch (const std::exception& error) {
                entry.error = error.what();
            }
            stored.insert_or_assign(id, std::move(entry));
        }
    };
    std::unordered_map<std::string, std::vector<TurnRecord>> live;
    {
        const auto view = ReadThenLockCommits(store, in_flight, read_stored);
        if (!view.stored_current) read_stored();
        for (const auto& id : ids) {
            auto records = in_flight.Records(id);
            if (!records.empty()) live.emplace(id, std::move(records));
        }
    }

    // Each member's subtree folded once; the group's total is the members'
    // totals merged, never a second fold of the same turns.
    RateMemo rate(resolve);
    const auto add = [&rate](TotalsAccumulator& fold, const std::vector<TurnRecord>& turns) {
        for (const auto& turn : turns) {
            fold.Add(turn, turn.usage.usage_reported ? rate(turn.provider, turn.model)
                                                     : std::nullopt);
        }
    };
    TotalsAccumulator group_total;
    for (std::size_t i = 0; i < members.size(); ++i) {
        MemberSpend row;
        row.session_id = members[i];
        row.includes_subagents = subtrees[i].size() > 1;
        TotalsAccumulator fold;
        bool skipped = false;
        for (const auto& id : subtrees[i]) {
            const Stored& entry = stored.at(id);
            if (!entry.readable) {
                skipped = true;
                ++spend.skipped_sessions;
                common::DefaultLogger().warn(
                    "cost-tracker: skipping unreadable cost history for session {}: {}", id,
                    entry.error);
            } else {
                add(fold, entry.turns);
            }
            if (const auto it = live.find(id); it != live.end()) {
                row.in_flight = true;
                add(fold, it->second);
            }
        }
        row.totals = fold.Finish(members[i]);
        // What could not be read is not $0: the figure is a floor.
        if (skipped) row.totals.total_cost_known = false;
        if (row.in_flight) spend.in_flight = true;
        group_total.Merge(row.totals);
        spend.members.push_back(std::move(row));
    }
    spend.total = group_total.Finish();
    if (spend.skipped_sessions > 0) spend.total.total_cost_known = false;
    std::stable_sort(spend.members.begin(), spend.members.end(),
                     [](const MemberSpend& a, const MemberSpend& b) {
                         return a.totals.total_cost > b.totals.total_cost;
                     });
    return spend;
}

nlohmann::json GroupSpendAsJson(const GroupSpend& spend) {
    nlohmann::json body = TotalsAsJson(spend.total);
    body["group_id"] = spend.group_id;
    body["in_flight"] = spend.in_flight;
    body["skipped_sessions"] = spend.skipped_sessions;
    nlohmann::json members = nlohmann::json::array();
    for (const auto& member : spend.members) {
        nlohmann::json row = TotalsAsJson(member.totals);
        row["includes_subagents"] = member.includes_subagents;
        row["in_flight"] = member.in_flight;
        members.push_back(std::move(row));
    }
    body["members"] = std::move(members);
    return body;
}

std::string FormatGroupSpend(const GroupSpend& spend, const agent::SessionGroupInfo& group) {
    std::ostringstream out;
    out << "  group " << group.name;
    if (!group.title.empty()) out << " (" << group.title << ")";
    out << ": " << spend.members.size() << " member(s), their subagents included\n\n";
    if (spend.total.total_turns == 0) {
        out << (spend.skipped_sessions > 0 ? "  no readable cost in this group\n"
                                           : "  no recorded cost yet in this group\n");
    } else {
        out << FormatSessionTotals(spend.total) << "\n  by member:\n";
        for (const auto& member : spend.members) {
            out << "  " << CostCell(member.totals.total_cost, member.totals.total_cost_known)
                << "  " << member.session_id;
            if (member.in_flight) out << "  (running)";
            out << '\n';
        }
    }
    if (spend.skipped_sessions > 0) {
        out << "  (" << spend.skipped_sessions
            << " session(s) with unreadable cost history not counted)\n";
    }
    return out.str();
}

}  // namespace minimal::cost_tracker
