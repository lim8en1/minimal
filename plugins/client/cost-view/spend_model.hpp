#pragma once

// The spend panel's wire model and formatters -- header-only and pure, like
// cost_view_format.hpp, so the tests read them without a feed or a screen.
//
// The wire is cost-tracker's "spend" body (plugins/server/cost-tracker/
// rpc_service.hpp, SpendAsJson): buckets oldest first, the window's total,
// and the current hour/day/week/month. Parsing never throws -- the payload is
// another plugin's -- and the same honesty rule as the status segment holds:
// an unknown cost is "cost?", a partly priced one a ">= $X" floor, never $0.

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "cost_view_format.hpp"

namespace minimal::client::cost_view {

// The periods, in the order the panel's key cycles them.
enum class SpendPeriod { kHour, kDay, kWeek, kMonth };

inline const char* SpendPeriodName(SpendPeriod period) {
    switch (period) {
        case SpendPeriod::kHour: return "hour";
        case SpendPeriod::kDay: return "day";
        case SpendPeriod::kWeek: return "week";
        case SpendPeriod::kMonth: return "month";
    }
    return "day";
}

inline std::optional<SpendPeriod> ParseSpendPeriod(std::string_view name) {
    for (const auto period :
         {SpendPeriod::kHour, SpendPeriod::kDay, SpendPeriod::kWeek, SpendPeriod::kMonth}) {
        if (name == SpendPeriodName(period)) return period;
    }
    return std::nullopt;
}

inline SpendPeriod NextSpendPeriod(SpendPeriod period) {
    switch (period) {
        case SpendPeriod::kHour: return SpendPeriod::kDay;
        case SpendPeriod::kDay: return SpendPeriod::kWeek;
        case SpendPeriod::kWeek: return SpendPeriod::kMonth;
        case SpendPeriod::kMonth: return SpendPeriod::kHour;
    }
    return SpendPeriod::kDay;
}

// One bucket, or the window's total (no label).
struct SpendRow {
    std::string label;
    double cost = 0.0;
    bool cost_known = false;  // absent: unknown, never free
    int turns = 0;
    int unpriced_turns = 0;
};

struct SpendSnapshot {
    std::vector<SpendRow> buckets;  // oldest first, as sent
    SpendRow total;
    std::optional<SpendRow> today;
    std::optional<SpendRow> this_week;
    std::optional<SpendRow> this_month;
    int skipped_sessions = 0;
    // Older sessions a project scope could not place: not counted.
    int unplaced_sessions = 0;
    // The directory the server scoped the report to, symlinks resolved; ""
    // when unscoped (or from a server that predates project scopes).
    std::string project;
};

inline SpendRow ParseSpendRow(const nlohmann::json& row) {
    SpendRow parsed;
    parsed.label = SafeValue<std::string>(row, "label", "");
    parsed.cost = SafeValue<double>(row, "cost", 0.0);
    // Known only with a figure to be known: a missing or mistyped cost read
    // as the fallback 0.0 rendered "$0.0000".
    const auto cost = row.is_object() ? row.find("cost") : row.end();
    parsed.cost_known = SafeValue<bool>(row, "cost_known", false) && cost != row.end() &&
                        cost->is_number();
    parsed.turns = std::max(SafeValue<int>(row, "turns", 0), 0);
    parsed.unpriced_turns = std::max(SafeValue<int>(row, "unpriced_turns", 0), 0);
    // A negative or non-finite figure is corruption: unknown, not a refund.
    if (!std::isfinite(parsed.cost) || parsed.cost < 0.0) {
        parsed.cost = 0.0;
        parsed.cost_known = false;
    }
    return parsed;
}

// nullopt: not a spend body (a refusal's text, garbage, another shape).
inline std::optional<SpendSnapshot> ParseSpend(const std::string& payload) {
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(payload);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!body.is_object()) return std::nullopt;
    const auto buckets = body.find("buckets");
    if (buckets == body.end() || !buckets->is_array()) return std::nullopt;
    SpendSnapshot snapshot;
    snapshot.project = SafeValue<std::string>(body, "project", "");
    for (const auto& bucket : *buckets) snapshot.buckets.push_back(ParseSpendRow(bucket));
    // No window total is no report: the panel's total line would read $0
    // over buckets that show real spend.
    // An empty total ({}) counts as none: its 0 turns drew "$0.0000".
    const auto total = body.find("total");
    if (total == body.end() || !total->is_object() || !total->contains("turns") ||
        !total->at("turns").is_number()) {
        return std::nullopt;
    }
    snapshot.total = ParseSpendRow(*total);
    if (const auto current = body.find("current");
        current != body.end() && current->is_object()) {
        const auto pick = [&current](const char* key) -> std::optional<SpendRow> {
            const auto it = current->find(key);
            if (it == current->end() || !it->is_object()) return std::nullopt;
            return ParseSpendRow(*it);
        };
        snapshot.today = pick("day");
        snapshot.this_week = pick("week");
        snapshot.this_month = pick("month");
    }
    snapshot.skipped_sessions = std::max(SafeValue<int>(body, "skipped_sessions", 0), 0);
    snapshot.unplaced_sessions = std::max(SafeValue<int>(body, "unplaced_sessions", 0), 0);
    return snapshot;
}

// "-" for a bucket nothing happened in; otherwise FormatTotals' three-way rule.
inline std::string FormatSpendCost(const SpendRow& row) {
    if (row.turns <= 0) return "-";
    if (!std::isfinite(row.cost) || row.cost < 0.0) return "cost?";
    if (row.cost_known) return FormatCost(row.cost);
    if (row.cost > 0.0) return ">= " + FormatCostFloor(row.cost);
    return "cost?";
}

// The bar's cell count: proportional to the window's largest bucket, at
// least one cell for any spend at all, none for none.
inline int SpendBarCells(double cost, double max_cost, int width) {
    if (!(cost > 0.0) || !(max_cost > 0.0) || width <= 0) return 0;
    const double share = std::min(cost / max_cost, 1.0);
    return std::max(1, static_cast<int>(std::lround(share * width)));
}

inline std::string SpendBar(double cost, double max_cost, int width) {
    std::string bar;
    for (int i = SpendBarCells(cost, max_cost, width); i > 0; --i) bar += "█";
    return bar;
}

// "today $1.23 · this week $4.56 · this month $7.89"; "" before any data.
inline std::string FormatSpendSummary(const SpendSnapshot& snapshot) {
    std::string text;
    const auto append = [&text](const char* name, const std::optional<SpendRow>& row) {
        if (!row) return;
        if (!text.empty()) text += " · ";
        text += name;
        text += ' ';
        // A period with nothing in it spent nothing: FormatCost's zero, not a dash.
        text += row->turns <= 0 ? FormatCost(0.0) : FormatSpendCost(*row);
    };
    append("today", snapshot.today);
    append("this week", snapshot.this_week);
    append("this month", snapshot.this_month);
    return text;
}

}  // namespace minimal::client::cost_view
