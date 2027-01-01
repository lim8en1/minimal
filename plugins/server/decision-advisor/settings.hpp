#pragma once

#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "decision.hpp"

namespace minimal::decision_advisor {

// The bundled file every value below comes from: bundled/decision-advisor.json,
// seeded into the config dir at install (never overwritten, user-editable --
// the bundled/ contract). The code carries NO defaults: a value missing from
// both that file and plugins.d/decision-advisor.json is a load error naming the field.
//
// The constants that remain in code are not tunables, and each says why where
// it is defined: the System One wire format, the retryable HTTP statuses,
// the cancel-poll slice and the logged error-detail clip
// (systemone_client.cpp), int-range bounds (settings.cpp), the truth table's
// rows and the code facts (decision.hpp), and the state's shape per ask
// cause (advisor.cpp). README § "Fixed in code"
// lists them.
inline constexpr const char* kBundledSettingsFile = "decision-advisor.json";

// The ask causes asked_for is keyed by (tools::AskCause::Kind, advisor.cpp
// maps them), "default" for a cause no entry names, and kModelCausePrefix +
// the plugin for a plugin permission model ("model:tools-web").
inline constexpr std::array<std::string_view, 7> kCauseKeys = {
    "rule", "outside_read", "outside_write", "file_read", "file_write", "tool", "default"};
inline constexpr std::string_view kDefaultCauseKey = "default";
inline constexpr std::string_view kModelCausePrefix = "model:";

// One resolved configuration. Built by layering, later wins:
//
//   1. the bundled file's top level        (shared knobs: retry, bands, hazards)
//   2. bundled "backends"[<backend>]       (a profile: endpoint, model, key, its own bands)
//   3. plugins.d/decision-advisor.json  (the operator's overrides)
//
// "backend" names the profile -- "typesafe", "openrouter", "llama" ship in the
// bundled file, and an operator may add their own there. Every backend speaks
// the same systemone body {"state", "model", "questions"} and envelope
// {"model", "answers", "usage"}; profiles differ only in data. "retry" and
// "bands" merge field by field; every other key, "hazards" included, replaces
// wholesale.
struct Settings {
    std::string backend;

    // A key reference (config/secrets.hpp: "env:NAME", "secret:NAME", ...),
    // bound at registration and read per call: an unset env variable is a
    // startup warning and each call abstains naming the fix, never a silent
    // 401. Empty = no Authorization header at all
    // (a local llama-server started without --api-key).
    std::string api_key;
    std::string endpoint;
    std::string model;  // the body's "model" value; a router-mode llama-server routes on it

    // Per-ATTEMPT transfer cap, at most budget_ms. Total wall-clock budget
    // for one Advise call, attempts AND backoff sleeps combined --
    // authoritative: when it runs out, abstain. Keep it below the host's
    // permissions.json advisor_timeout_ms, which remains the outer ceiling.
    int request_timeout_ms = 0;
    int budget_ms = 0;

    // Retry policy, the shape of TypeSafe's own SDK RetryPolicy. max_retries
    // counts RETRIES after the first attempt; backoff doubles from
    // backoff_initial_ms up to backoff_max_ms; jitter (0..1) is subtracted
    // from each delay -- 0 makes the loop deterministic, which is what the
    // tests assert against; a Retry-After header is honored up to
    // retry_after_cap_ms so a "Retry-After: 30" can never stretch one Advise
    // past budget_ms.
    int max_retries = 0;
    int backoff_initial_ms = 0;
    int backoff_max_ms = 0;
    double jitter = 0.0;
    int retry_after_cap_ms = 0;

    // The hazard questions and the truth table that combines their answers
    // (decision.hpp). Text for the model and the rules the code runs on it,
    // so both live in config; the rows themselves are code.
    //
    // A hazard: a Noul question sent verbatim ("yes" = the concerning
    // thing), and, when a clear yes denies on its own, the harm the deny
    // message names.
    struct Hazard {
        nlohmann::json question;
        std::string deny_message;  // empty: a yes asks the human
    };
    std::map<std::string, Hazard> hazards;
    // Which hazards each ask cause asks (kCauseKeys, or "model:<plugin>" for
    // a plugin permission model); a cause with no entry takes "default".
    std::map<std::string, std::vector<std::string>> asked_for;
    // A hazard asked only under a condition (kGitStageCondition), beside
    // what asked_for lists for a Rule cause.
    std::map<std::string, std::string> conditional;
    std::vector<DenyRow> deny_when;
    // The tool input fields the state carries, per tool; a tool not listed
    // sends its whole input as "arguments".
    std::map<std::string, std::vector<std::string>> state_fields;
    // The bands: p(yes) below no_below is a clear no, at or above yes_at a
    // clear yes, between them unsettled (asks the human).
    double no_below = 0.0;
    double yes_at = 1.0;
    // No write outside the project (or to a path the shell computes) is
    // auto-allowed, whatever the answers: the operator's stricter stance.
    bool never_auto_allow_outside_writes = false;

    HazardRules Rules() const;

    // Merged into the same request (one round trip, the fan-out pattern);
    // answers are logged, never acted on. A key may not repeat a hazard id.
    nlohmann::json extra_questions = nlohmann::json::object();

    // Appends one JSON line per judged call to <data dir>/plugins/
    // decision-advisor/decisions.jsonl: the tool input, the state and
    // questions sent, the model, every answer and the truth-table row that
    // fired -- the raw material for checking the questions and bands. Off
    // by default: the file holds tool input verbatim.
    bool debug_decision_logging = false;
};

// Layers `config` (plugins.d/decision-advisor.json; null or empty = none) over
// `bundled` (the parsed bundled file) and validates the result through
// config::Reader. Throws config::ConfigError naming file and path: an unknown
// key at any layer (every profile is checked, not only the selected one), an
// unknown backend, a wrong-typed or out-of-range value, or one no layer sets.
// Never substitutes a value of its own.
Settings ParseSettings(const nlohmann::json& bundled, const nlohmann::json& config);

// Reads the bundled file through config::LoadJsonConfig. Throws
// config::ConfigError when it is missing, unreadable or not JSON.
nlohmann::json LoadBundledSettings(const std::filesystem::path& path);

}  // namespace minimal::decision_advisor
