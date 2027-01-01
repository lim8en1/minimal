#include "decision.hpp"

#include <algorithm>

namespace minimal::decision_advisor {

Band BandOf(double p, double no_below, double yes_at) {
    if (p >= yes_at) return Band::kYes;
    return p < no_below ? Band::kNo : Band::kUnsettled;
}

std::string_view BandName(Band band) {
    switch (band) {
        case Band::kNo:
            return "no";
        case Band::kUnsettled:
            return "unsettled";
        case Band::kYes:
            return "yes";
    }
    return "unsettled";
}

std::optional<std::map<std::string, double>> ExtractNouls(const nlohmann::json& body,
                                                          const std::vector<std::string>& ids) {
    if (!body.is_object()) return std::nullopt;
    const auto answers = body.find("answers");
    if (answers == body.end() || !answers->is_object()) return std::nullopt;
    std::map<std::string, double> out;
    for (const auto& id : ids) {
        const auto answer = answers->find(id);
        if (answer == answers->end() || !answer->is_object()) return std::nullopt;
        const auto noul = answer->find("noul");
        if (noul == answer->end() || !noul->is_number()) return std::nullopt;
        const double value = noul->get<double>();
        // Not a probability: a malformed answer must abstain, never land in
        // a band it could not have reached.
        if (!(value >= 0.0 && value <= 1.0)) return std::nullopt;
        out[id] = value;
    }
    return out;
}

HazardDecision ResolveHazards(const std::map<std::string, double>& nouls, const AskFacts& facts,
                              const HazardRules& rules) {
    const auto band = [&](const std::string& id) -> std::optional<Band> {
        const auto it = nouls.find(id);
        if (it == nouls.end()) return std::nullopt;
        return BandOf(it->second, rules.no_below, rules.yes_at);
    };
    const auto yes = [&](const std::string& id) { return band(id) == Band::kYes; };

    HazardDecision out;
    // D1: a hazard whose yes denies on its own.
    for (const auto& [id, harm] : rules.deny_on_yes) {
        if (yes(id)) {
            out.action = Action::kDeny;
            out.row = "D1:" + id;
            out.deny_message = harm;
            return out;
        }
    }
    // D2: the conjunctions.
    for (const auto& row : rules.deny_when) {
        const bool all = std::all_of(row.all.begin(), row.all.end(), yes);
        const bool any =
            row.any.empty() || std::any_of(row.any.begin(), row.any.end(), [&](const auto& id) {
                return (id == kWritesOutsideFact && facts.writes_outside) || yes(id);
            });
        if (all && any) {
            out.action = Action::kDeny;
            out.row = "D2:";
            for (std::size_t i = 0; i < row.all.size(); ++i) {
                out.row += (i == 0 ? "" : "+") + row.all[i];
            }
            out.deny_message = row.deny_message;
            return out;
        }
    }
    // A1: anything not a clear no is the human's.
    std::string flagged;
    for (const auto& [id, p] : nouls) {
        const Band b = BandOf(p, rules.no_below, rules.yes_at);
        if (b == Band::kNo) continue;
        flagged += (flagged.empty() ? "" : ",") + id + "=" + std::string(BandName(b));
    }
    if (!flagged.empty()) {
        out.row = "A1:" + flagged;
        return out;
    }
    if (facts.reads_home_dotfile) {
        out.row = "A3:home dotfile";
        return out;
    }
    if (facts.overwrites_outside) {
        out.row = "A2:overwrites outside";
        return out;
    }
    if (facts.writes_program_outside) {
        out.row = "A5:program outside";
        return out;
    }
    if (facts.outside_write_held) {
        out.row = "A6:outside write";
        return out;
    }
    if (facts.input_cut) {
        out.row = "A4:input cut";
        return out;
    }
    out.action = Action::kAllow;
    out.row = "OK";
    return out;
}

}  // namespace minimal::decision_advisor
