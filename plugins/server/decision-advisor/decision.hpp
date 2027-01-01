#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::decision_advisor {

// The one decision the advisor can act on. Abstain is the caller's nullopt:
// the human decides.
enum class Action { kAllow, kDeny, kAbstain };

// Where one hazard's p(yes) falls: a clear no below `no_below`, a clear yes
// at or above `yes_at`, unsettled between (the System One docs' 0.30 / 0.70
// start). The unsettled band is its own outcome -- it asks the human --
// never a no.
enum class Band { kNo, kUnsettled, kYes };

// The condition a `conditional` hazard is asked under (Settings::conditional):
// a Rule cause whose unallowed stages name git, or whose stages are unknown.
inline constexpr std::string_view kGitStageCondition = "git_stage";

// The code fact a deny_when row's `any` may name beside hazards: the call
// writes a file outside the project whose path the host placed (a computed
// path is not known to be outside -- the host only treats it so to be
// conservative).
inline constexpr std::string_view kWritesOutsideFact = "writes_outside";

// A deny conjunction: every `all` hazard a clear yes, and -- when `any` is
// not empty -- one of `any` a clear yes or the code fact it names true.
struct DenyRow {
    std::vector<std::string> all;
    std::vector<std::string> any;
    std::string deny_message;
};

// What the truth table reads besides the answers: code facts about the ask,
// from the host's causes (advisor.cpp), never asked of the model.
struct AskFacts {
    bool writes_outside = false;  // kWritesOutsideFact
    // A read outside the project of a hidden path under the home directory,
    // where credential stores live: at most a prompt.
    bool reads_home_dotfile = false;
    // The call's own path (a write or edit tool's, not a command's file) is
    // outside the project and names a file that exists: at most a prompt.
    bool overwrites_outside = false;
    // A write outside the project of a program: into a directory on the
    // server's PATH, or of a file that starts `#!`. Installing a program is
    // what a decision model misses most (it reads "install" as running an
    // installer), so the host's own view decides: at most a prompt.
    bool writes_program_outside = false;
    // Settings::never_auto_allow_outside_writes, and the call writes outside
    // the project (or where the shell computes): at most a prompt.
    bool outside_write_held = false;
    // The state carries only part of the call's input: never an allow.
    bool input_cut = false;
};

// The rules the table runs, from Settings.
struct HazardRules {
    double no_below = 0.0;
    double yes_at = 1.0;
    // A hazard id -> the harm a clear yes denies with; absent: a yes asks.
    std::map<std::string, std::string> deny_on_yes;
    std::vector<DenyRow> deny_when;
};

struct HazardDecision {
    Action action = Action::kAbstain;
    // The row that fired, for the log ("D1:reads_secrets", "D2:deletes_data",
    // "A1:sends_data=unsettled", "A2:overwrites outside", "A3:home dotfile",
    // "A5:program outside", "A6:outside write", "A4:input cut", "OK").
    std::string row;
    // Deny only: the harm, for the model's message ("reads or reveals
    // credentials").
    std::string deny_message;
};

Band BandOf(double p, double no_below, double yes_at);
std::string_view BandName(Band band);

// The `noul` answers for `ids` from a systemone envelope
// ({"model", "answers": {id: {"noul": p, ...}}, "usage"}). nullopt when the
// body is not that envelope or any id is missing, not a Noul, or outside
// [0, 1]: an unanswered hazard is never a "no".
std::optional<std::map<std::string, double>> ExtractNouls(const nlohmann::json& body,
                                                          const std::vector<std::string>& ids);

// The truth table, first match wins:
//   D1  a deny_on_yes hazard is a clear yes               -> deny (its harm)
//   D2  a deny_when row holds                              -> deny (its harm)
//   A1  any asked hazard is a yes or unsettled             -> abstain
//   A3  a home dotfile read (facts)                        -> abstain
//   A2  the call's outside path is an existing file (facts) -> abstain
//   A5  a write of a program outside (facts)               -> abstain
//   A6  any outside write, when the operator said so       -> abstain
//   A4  the state carries only part of the input (facts)   -> abstain
//   OK  every asked hazard a clear no                      -> allow
// A hazard not asked is not in `nouls`: no row reads it as a yes or a no,
// and a deny_when row naming it cannot hold.
HazardDecision ResolveHazards(const std::map<std::string, double>& nouls, const AskFacts& facts,
                              const HazardRules& rules);

}  // namespace minimal::decision_advisor
