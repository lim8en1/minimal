#include "cost_command.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

#include "minimal/commands/command_context.hpp"
#include "minimal/common/logger.hpp"

#include "commit_read.hpp"

namespace minimal::cost_tracker {

std::string CostCell(double cost, bool known) {
    if (known) return FormatCost(cost);
    if (cost > 0.0) return ">= " + FormatCost(cost);
    return "?";
}

namespace {

struct Column {
    std::string header;
    std::vector<std::string> cells;
    bool right_aligned;
};

std::size_t Width(const Column& column) {
    std::size_t width = column.header.size();
    for (const auto& cell : column.cells) width = std::max(width, cell.size());
    return width;
}

// Column widths come from the CONTENT -- a fixed-width model column let one
// long model id push every later column out of alignment.
std::string FormatTable(const std::vector<Column>& columns) {
    std::vector<std::size_t> widths;
    widths.reserve(columns.size());
    for (const auto& column : columns) widths.push_back(Width(column));

    constexpr std::size_t kHeader = static_cast<std::size_t>(-1);
    std::ostringstream out;
    const auto emit_row = [&](const std::size_t row) {
        out << "  ";
        for (std::size_t i = 0; i < columns.size(); ++i) {
            if (i > 0) out << "  ";
            const std::string& text =
                row < columns[i].cells.size() ? columns[i].cells[row] : columns[i].header;
            if (columns[i].right_aligned) {
                out << std::setw(static_cast<int>(widths[i])) << std::right << text;
            } else {
                out << std::setw(static_cast<int>(widths[i])) << std::left << text;
            }
        }
        out << '\n';
    };

    emit_row(kHeader);
    if (!columns.empty()) {
        for (std::size_t row = 0; row < columns.front().cells.size(); ++row) emit_row(row);
    }
    return out.str();
}

std::string FormatAllSessions(const std::vector<std::string>& session_ids, CostStore& store,
                              RateTable& rates) {
    struct Row {
        std::string session_id;
        std::string parent;
        SessionTotals totals;
    };
    std::vector<Row> rows;
    rows.reserve(session_ids.size());
    int skipped = 0;
    for (const auto& id : session_ids) {
        try {
            const auto history = store.Load(id);
            Row row;
            row.session_id = id;
            row.parent = history.parent_session_id;
            row.totals = Aggregate(id, history.parent_session_id, history.turns,
                                   rates.Resolver());
            rows.push_back(std::move(row));
        } catch (const std::exception& error) {
            // One corrupt blob must not lose the report: skip it, logged and
            // counted in the footer like every other report's skips; the
            // per-session /cost path surfaces the error with its name.
            ++skipped;
            minimal::common::DefaultLogger().warn(
                "cost-tracker: skipping unreadable cost history for session {}: {}", id,
                error.what());
        }
    }
    // Root sessions first (most spend first), then their subagents adjacent
    // to their parent -- the same adjacency the tab bar uses. Grouping by
    // parent id (not sorting by it as a string) and walking depth-first is
    // what actually interleaves them: sorting alone can only ever produce
    // "all roots, then all children" or "all children, then all roots" as
    // two blocks, never a child immediately after ITS OWN parent's row.
    std::unordered_map<std::string, std::vector<std::size_t>> children_by_parent;
    std::vector<std::size_t> roots;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].parent.empty()) {
            roots.push_back(i);
        } else {
            children_by_parent[rows[i].parent].push_back(i);
        }
    }
    const auto by_cost_desc = [&rows](std::size_t a, std::size_t b) {
        return rows[a].totals.total_cost > rows[b].totals.total_cost;
    };
    std::stable_sort(roots.begin(), roots.end(), by_cost_desc);
    for (auto& [parent, kids] : children_by_parent) {
        std::stable_sort(kids.begin(), kids.end(), by_cost_desc);
    }

    // Explicit stack, not recursion: a subagent-of-a-subagent chain's depth
    // is model-influenced (the same reasoning tools-bash's command scanner
    // walk uses), and this is a report path, not a place to trust the data
    // to stay shallow.
    std::vector<std::size_t> ordered;
    ordered.reserve(rows.size());
    std::vector<std::size_t> stack(roots.rbegin(), roots.rend());
    while (!stack.empty()) {
        const std::size_t i = stack.back();
        stack.pop_back();
        ordered.push_back(i);
        if (auto it = children_by_parent.find(rows[i].session_id); it != children_by_parent.end()) {
            for (auto rit = it->second.rbegin(); rit != it->second.rend(); ++rit) {
                stack.push_back(*rit);
            }
        }
    }
    // A "parent" pointing at a session not present in `rows` at all (its own
    // blob was corrupt and skipped above, or a parent/child cycle) is never
    // reached from a root -- append it rather than silently drop it from the
    // report, most-spend-first like the roots.
    if (ordered.size() != rows.size()) {
        std::vector<bool> placed(rows.size(), false);
        for (const std::size_t i : ordered) placed[i] = true;
        std::vector<std::size_t> orphans;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (!placed[i]) orphans.push_back(i);
        }
        std::stable_sort(orphans.begin(), orphans.end(), by_cost_desc);
        ordered.insert(ordered.end(), orphans.begin(), orphans.end());
    }

    std::ostringstream out;
    for (const std::size_t row_index : ordered) {
        const auto& row = rows[row_index];
        out << CostCell(row.totals.total_cost, row.totals.total_cost_known);
        out << "  " << row.session_id;
        if (!row.parent.empty()) out << "  (subagent of " << row.parent << ")";
        if (row.totals.unpriced_turns > 0) {
            out << "  [" << row.totals.unpriced_turns << " turn(s) unpriced]";
        }
        if (row.totals.partial_turns > 0) {
            out << "  [" << row.totals.partial_turns << " turn(s) partly reported]";
        }
        out << '\n';
    }
    if (skipped > 0) {
        out << "  (" << skipped << " session(s) with unreadable cost history not counted)\n";
    }
    return out.str();
}

}  // namespace

std::string FormatCost(double usd) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(4) << '$' << usd;
    return out.str();
}

std::string FormatTokens(std::int64_t tokens) {
    std::string digits = std::to_string(tokens);
    int group = 0;
    for (int i = static_cast<int>(digits.size()) - 1; i > 0; --i) {
        if (++group % 3 == 0) digits.insert(static_cast<std::size_t>(i), ",");
    }
    return digits;
}

std::string FormatSessionTotals(const SessionTotals& totals) {
    // OpenAI-shaped backends have no cache writes (often no reads either);
    // an all-zero cache column is pure noise, dropped the same way the
    // {token_detail} status segment drops zero fields.
    const bool show_cache =
        std::any_of(totals.models.begin(), totals.models.end(),
                    [](const ModelTotals& model) {
                        return model.cache_read_tokens > 0 || model.cache_write_tokens > 0;
                    });

    Column models{"model", {}, false};
    Column turns{"turns", {}, true};
    Column in{"in", {}, true};
    Column out{"out", {}, true};
    Column cache{"cache r/w", {}, true};
    Column cost{"cost", {}, true};
    for (const auto& model : totals.models) {
        models.cells.push_back(model.model.empty() ? "(unknown)" : model.model);
        turns.cells.push_back(std::to_string(model.turns));
        in.cells.push_back(FormatTokens(model.input_tokens));
        out.cells.push_back(FormatTokens(model.output_tokens));
        if (show_cache) {
            cache.cells.push_back(FormatTokens(model.cache_read_tokens) + "/" +
                                  FormatTokens(model.cache_write_tokens));
        }
        cost.cells.push_back(CostCell(model.cost, model.cost_known));
    }

    std::vector<Column> columns;
    columns.push_back(std::move(models));
    columns.push_back(std::move(turns));
    columns.push_back(std::move(in));
    columns.push_back(std::move(out));
    if (show_cache) columns.push_back(std::move(cache));
    columns.push_back(std::move(cost));

    std::string table = FormatTable(columns);

    std::ostringstream report;
    report << table;
    report << "  total " << totals.total_turns << " turn(s), est. "
           << CostCell(totals.total_cost, totals.total_cost_known);
    if (totals.unpriced_turns > 0) {
        report << "  (" << totals.unpriced_turns
               << " turn(s) unpriced -- prices refresh at server start; refresh now with "
                  "minimal plugin call cost-tracker refresh_rates)";
    }
    if (totals.partial_turns > 0) {
        report << "  (" << totals.partial_turns
               << " turn(s) partly reported -- a failed turn or a round the backend gave no "
                  "usage for; their reported rounds are priced, so the total is a floor)";
    }
    report << '\n';
    return report.str();
}

std::string FormatSpend(const SpendReport& report) {
    const auto has_cache = [](const SessionTotals& totals) {
        return std::any_of(totals.models.begin(), totals.models.end(), [](const ModelTotals& m) {
            return m.cache_read_tokens > 0 || m.cache_write_tokens > 0;
        });
    };
    const bool show_cache = std::any_of(report.buckets.begin(), report.buckets.end(),
                                        [&](const SpendBucket& b) { return has_cache(b.totals); });
    const bool show_unpriced = report.window.unpriced_turns > 0;
    const bool show_partial = report.window.partial_turns > 0;

    Column label{SpendPeriodName(report.period), {}, false};
    Column turns{"turns", {}, true};
    Column in{"in", {}, true};
    Column out{"out", {}, true};
    Column cache{"cache r/w", {}, true};
    Column cost{"cost", {}, true};
    Column unpriced{"unpriced", {}, true};
    Column partial{"partial", {}, true};
    for (const auto& bucket : report.buckets) {
        const SessionTotals& totals = bucket.totals;
        label.cells.push_back(bucket.bounds.label);
        // An empty bucket is a dash, not a column of zeros: the rows with
        // spend are what the eye should find.
        const bool empty = totals.total_turns == 0;
        std::int64_t tokens_in = 0;
        std::int64_t tokens_out = 0;
        std::int64_t cache_read = 0;
        std::int64_t cache_write = 0;
        for (const auto& model : totals.models) {
            tokens_in += model.input_tokens;
            tokens_out += model.output_tokens;
            cache_read += model.cache_read_tokens;
            cache_write += model.cache_write_tokens;
        }
        turns.cells.push_back(empty ? "-" : std::to_string(totals.total_turns));
        in.cells.push_back(empty ? "-" : FormatTokens(tokens_in));
        out.cells.push_back(empty ? "-" : FormatTokens(tokens_out));
        if (show_cache) {
            cache.cells.push_back(empty ? "-"
                                        : FormatTokens(cache_read) + "/" + FormatTokens(cache_write));
        }
        cost.cells.push_back(empty ? "-" : CostCell(totals.total_cost, totals.total_cost_known));
        if (show_unpriced) {
            unpriced.cells.push_back(totals.unpriced_turns > 0 ? std::to_string(totals.unpriced_turns)
                                                               : "");
        }
        // Why a bucket's cost is a floor when nothing in it was unpriced.
        if (show_partial) {
            partial.cells.push_back(totals.partial_turns > 0 ? std::to_string(totals.partial_turns)
                                                             : "");
        }
    }
    std::vector<Column> columns;
    columns.push_back(std::move(label));
    columns.push_back(std::move(turns));
    columns.push_back(std::move(in));
    columns.push_back(std::move(out));
    if (show_cache) columns.push_back(std::move(cache));
    columns.push_back(std::move(cost));
    if (show_unpriced) columns.push_back(std::move(unpriced));
    if (show_partial) columns.push_back(std::move(partial));

    std::ostringstream report_text;
    if (!report.project.empty()) report_text << "  project " << report.project << "\n\n";
    report_text << FormatTable(columns) << '\n';
    const std::string span = "last " + std::to_string(report.buckets.size()) + " " +
                             SpendPeriodName(report.period) +
                             (report.buckets.size() == 1 ? "" : "s");
    if (report.window.total_turns == 0) {
        // "recorded" only when nothing was missed: unreadable or unplaced
        // histories may hold the window's cost (/cost project's rule).
        const bool missed = report.skipped_sessions > 0 || report.unplaced_sessions > 0;
        report_text << (missed ? "  no readable cost in the " : "  no recorded cost in the ")
                    << span << '\n';
    } else {
        // The window's per-model split is /cost's own table, total line and
        // unpriced note included.
        report_text << "  " << span << " by model:\n" << FormatSessionTotals(report.window);
    }
    if (report.skipped_sessions > 0) {
        report_text << "  (" << report.skipped_sessions
                    << " session(s) with unreadable cost history not counted)\n";
    }
    if (report.unplaced_sessions > 0) {
        report_text << "  (" << report.unplaced_sessions
                    << " older session(s) not counted: the session list could not place them "
                       "in a project; try again shortly)\n";
    }
    return report_text.str();
}

commands::CommandResult CostCommand::ExecuteBy(const std::vector<std::string>& positional,
                                               ProjectScope* scope) {
    const auto usage = [this](const std::string& problem) {
        return commands::CommandResult::Error(problem + " -- usage: " + std::string(Usage()));
    };
    if (positional.size() < 2 || positional.size() > 3) {
        return usage("`/cost by` takes a period and an optional count");
    }
    const auto period = ParseSpendPeriod(positional[1]);
    if (!period) return usage("unknown period '" + positional[1] + "'");
    int count = DefaultSpendBuckets(*period);
    if (positional.size() == 3) {
        std::int64_t parsed = 0;
        const std::string& text = positional[2];
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
        if (error != std::errc() || end != text.data() + text.size()) {
            return usage("'" + text + "' is not a count");
        }
        if (auto problem = SpendCountError(parsed); !problem.empty()) return usage(problem);
        count = static_cast<int>(parsed);
    }
    try {
        return commands::CommandResult::Ok(
            FormatSpend(BuildSpendReport(store_, rates_, *period, count, clock_, scope)));
    } catch (const std::exception& error) {
        return commands::CommandResult::Error(error.what());
    }
}

commands::CommandResult CostCommand::ExecuteProject(commands::CommandContext& context,
                                                    const std::vector<std::string>& positional) {
    // "This project" is the session's own root: the directory its client
    // was started in, the same one every project-scoped list uses. Fixed at
    // session creation, so reading it off the worker is safe.
    const std::string root = context.has_session() ? context.session().project_root().string() : "";
    if (auto problem = ProjectRootError(root); !problem.empty()) {
        return commands::CommandResult::Error("this session has no project directory: " + problem);
    }
    ProjectScope scope(root, stored_projects_);
    if (positional.size() > 1) {
        if (positional[1] != "by") {
            return commands::CommandResult::Error("unknown argument '" + positional[1] +
                                                  "' -- usage: " + std::string(Usage()));
        }
        return ExecuteBy({positional.begin() + 1, positional.end()}, &scope);
    }
    // Folded as each history is read: the project's whole history is never
    // held at once.
    const RateResolver resolve = rates_.Resolver();
    RateMemo rate(resolve);
    TotalsAccumulator totals;
    bool any_turn = false;
    const StoredSessions stored =
        ForEachStoredSession(store_, &scope, [&](const std::string&, const SessionHistory& history) {
            for (const auto& turn : history.turns) {
                any_turn = true;
                totals.Add(turn, turn.usage.usage_reported ? rate(turn.provider, turn.model)
                                                           : std::nullopt);
            }
        });
    std::ostringstream out;
    if (!any_turn) {
        // "yet" only when nothing was missed: unreadable or unplaced
        // histories may well hold this project's cost.
        if (stored.skipped_sessions > 0 || stored.unplaced_sessions > 0) {
            out << "no readable cost under " << scope.root() << '\n';
        } else {
            out << "no recorded cost yet under " << scope.root() << '\n';
        }
    } else {
        out << "  project " << scope.root() << ": " << stored.sessions << " session(s)\n\n"
            << FormatSessionTotals(totals.Finish());
    }
    if (stored.skipped_sessions > 0) {
        out << "  (" << stored.skipped_sessions
            << " session(s) with unreadable cost history not counted)\n";
    }
    if (stored.unplaced_sessions > 0) {
        out << "  (" << stored.unplaced_sessions
            << " older session(s) not counted: the session list could not place them in a "
               "project; try again shortly)\n";
    }
    return commands::CommandResult::Ok(out.str());
}

commands::CommandResult CostCommand::ExecuteGroup(commands::CommandContext& context) {
    if (!context.has_session()) {
        return commands::CommandResult::Error("/cost group reports the run group of a session");
    }
    if (index_ == nullptr || !groups_.available()) {
        return commands::CommandResult::Error("this server cannot tell which run group a "
                                              "session is in");
    }
    try {
        // A subagent's group is its root's: only top-level sessions are
        // members.
        const std::string root = RootOf(*index_, context.session().session_id());
        const auto group = groups_.group_of(root);
        if (!group) return commands::CommandResult::Error("this session is in no run group");
        const auto members = groups_.members(group->group_id);
        if (!members) {
            return commands::CommandResult::Error("the members of group '" + group->name +
                                                  "' cannot be listed; try again shortly");
        }
        const auto spend = CollectGroupSpend(
            group->group_id, *members, store_, in_flight_, *index_,
            rates_.Resolver());
        return commands::CommandResult::Ok(FormatGroupSpend(spend, *group));
    } catch (const std::exception& error) {
        return commands::CommandResult::Error(error.what());
    }
}

commands::CommandResult CostCommand::Execute(commands::CommandContext& context,
                                             const commands::CommandArgs& args) {
    if (!store_.available()) {
        return commands::CommandResult::Error(
            "cost history is unavailable: the host does not provide plugin storage");
    }
    if (!args.positional.empty() && args.positional.front() == "by") {
        return ExecuteBy(args.positional, nullptr);
    }
    if (!args.positional.empty() && args.positional.front() == "project") {
        return ExecuteProject(context, args.positional);
    }
    if (args.positional.size() == 1 && args.positional.front() == "group") {
        return ExecuteGroup(context);
    }
    // Anything else -- a session id, a typo -- is refused: silently reporting
    // this session instead would read as the answer to what was asked.
    if (!args.positional.empty() &&
        (args.positional.size() > 1 || args.positional.front() != "all")) {
        // The first word past a keyword that takes none (`all`, `group`).
        const bool keyword =
            args.positional.front() == "all" || args.positional.front() == "group";
        const std::string& offending = keyword ? args.positional[1] : args.positional.front();
        return commands::CommandResult::Error("unknown argument '" + offending +
                                              "' -- usage: " + std::string(Usage()));
    }
    if (!args.positional.empty()) {
        const auto session_ids = store_.SessionIds();
        if (session_ids.empty()) {
            return commands::CommandResult::Ok("no recorded cost yet");
        }
        return commands::CommandResult::Ok(FormatAllSessions(session_ids, store_, rates_));
    }

    const std::string& session_id = context.session().session_id();
    SessionTotals totals;
    bool running = false;
    try {
        std::vector<TurnRecord> live;
        SessionHistory history;
        {
            // The two reads are one moment: a turn committing between them
            // would be counted twice (store + rounds) or not at all. The
            // history is decoded outside the commit lock (commit_read.hpp).
            const auto view = ReadThenLockCommits(
                store_, in_flight_, [&] { history = store_.Load(session_id); });
            if (!view.stored_current) history = store_.Load(session_id);
            live = in_flight_.Records(session_id);
        }
        running = !live.empty();
        if (history.turns.empty() && !running) {
            return commands::CommandResult::Ok("no recorded cost yet in this session");
        }
        history.turns.insert(history.turns.end(), std::make_move_iterator(live.begin()),
                             std::make_move_iterator(live.end()));
        totals = Aggregate(session_id, history.parent_session_id, history.turns,
                           rates_.Resolver());
    } catch (const std::exception& error) {
        return commands::CommandResult::Error(error.what());
    }
    std::string report = FormatSessionTotals(totals);
    // The running turn's rows count each of its models once; the round still
    // streaming has no usage yet, so this moves until the turn ends.
    if (running) report += "  (includes the running turn's rounds so far)\n";
    return commands::CommandResult::Ok(std::move(report));
}

}  // namespace minimal::cost_tracker
