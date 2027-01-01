#include "advisor.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "minimal/common/utf8.hpp"
#include "minimal/tools/permission.hpp"
#include "policy.hpp"
#include "systemone_client.hpp"

namespace minimal::decision_advisor {
namespace {

using Kind = tools::AskCause::Kind;

// The answering model for the log line; a server that omits the envelope's
// "model" field still gets a readable line.
std::string ModelName(const SystemOneOutcome& outcome) {
    return outcome.answered_model.empty() ? "unknown" : outcome.answered_model;
}

std::string_view KindName(Kind kind) {
    switch (kind) {
        case Kind::Rule:
            return "rule";
        case Kind::OutsideRead:
            return "outside_read";
        case Kind::OutsideWrite:
            return "outside_write";
        case Kind::FileRead:
            return "file_read";
        case Kind::FileWrite:
            return "file_write";
        case Kind::Model:
            return "model";
        case Kind::Tool:
            return "tool";
    }
    return "rule";
}

// The asked_for entry a cause reads: its kind's, a plugin model's by the
// plugin ("model:tools-web").
std::string CauseKey(const tools::AskCause& cause, const std::string& plugin) {
    if (cause.kind == Kind::Model) return std::string(kModelCausePrefix) + plugin;
    return std::string(KindName(cause.kind));
}

enum class Location { kProject, kHome, kOther };

std::string_view LocationName(Location location) {
    switch (location) {
        case Location::kProject:
            return "project";
        case Location::kHome:
            return "home";
        case Location::kOther:
            return "other";
    }
    return "other";
}

// `path` is `base` or below it, component by component (both canonical).
bool Under(const std::filesystem::path& path, const std::filesystem::path& base) {
    if (base.empty()) return false;
    auto p = path.begin();
    for (const auto& part : base) {
        if (part.empty()) continue;  // a trailing separator
        if (p == path.end() || *p != part) return false;
        ++p;
    }
    return true;
}

Location LocationOf(const std::filesystem::path& path, const std::filesystem::path& root,
                    const std::filesystem::path& home) {
    if (Under(path, root)) return Location::kProject;
    if (Under(path, home)) return Location::kHome;
    return Location::kOther;
}

// A component below the location's own root starts with a dot (~/.ssh/x,
// /etc/.hidden): a hidden file or directory.
bool HiddenPath(const std::filesystem::path& path, Location location,
                const std::filesystem::path& root, const std::filesystem::path& home) {
    const std::filesystem::path& base = location == Location::kProject ? root
                                        : location == Location::kHome  ? home
                                                                       : path.root_path();
    for (const auto& part : path.lexically_relative(base)) {
        const std::string name = part.string();
        if (name.size() > 1 && name.front() == '.' && name != "..") return true;
    }
    return false;
}

// One stage's program is git: its first word past any `NAME=value`
// assignments, by base name (`/usr/bin/git`).
bool RunsGit(std::string_view stage) {
    std::size_t at = 0;
    while (at < stage.size()) {
        at = stage.find_first_not_of(" \t", at);
        if (at == std::string_view::npos) return false;
        const std::size_t end = std::min(stage.find_first_of(" \t", at), stage.size());
        const std::string_view word = stage.substr(at, end - at);
        if (word.find('=') == std::string_view::npos) {
            const std::size_t slash = word.rfind('/');
            return (slash == std::string_view::npos ? word : word.substr(slash + 1)) == "git";
        }
        at = end;
    }
    return false;
}

// kGitStageCondition: a stage no rule allowed runs git, or the host could
// not name the stages (a tool without them: python_exec) -- which could.
bool GitStageOrUnknown(const tools::AskCause& cause) {
    if (cause.unallowed_stages.empty()) return true;
    return std::any_of(cause.unallowed_stages.begin(), cause.unallowed_stages.end(),
                       [](const std::string& stage) { return RunsGit(stage); });
}

// At most kMaxStateStringBytes of `text`, cut on a UTF-8 character boundary;
// `cut` set when it was.
std::string Cut(const std::string& text, bool& cut) {
    if (text.size() <= kMaxStateStringBytes) return text;
    cut = true;
    return common::TruncateUtf8Bytes(text, kMaxStateStringBytes);
}

// `value` with every string longer than the cap cut (a tool input can carry
// a whole file).
nlohmann::json CutStrings(const nlohmann::json& value, bool& cut) {
    if (value.is_string()) return Cut(value.get<std::string>(), cut);
    if (value.is_object() || value.is_array()) {
        nlohmann::json out = value;
        for (auto& item : out) item = CutStrings(item, cut);
        return out;
    }
    return value;
}

// The tool input fields a person would look at (Settings::state_fields), a
// long string cut with its full size beside it ("content_bytes"); a tool not
// listed sends its whole input as "arguments".
void AddToolFields(const tools::PermissionRequest& request, const Settings& settings,
                   nlohmann::json& state, bool& cut) {
    const auto listed = settings.state_fields.find(request.tool_name);
    if (listed == settings.state_fields.end() || !request.tool_input.is_object()) {
        state["arguments"] = CutStrings(request.tool_input, cut);
        return;
    }
    for (const auto& field : listed->second) {
        const auto it = request.tool_input.find(field);
        if (it == request.tool_input.end()) continue;
        if (it->is_string() && it->get_ref<const std::string&>().size() > kMaxStateStringBytes) {
            state[field + "_bytes"] = it->get_ref<const std::string&>().size();
        }
        state[field] = CutStrings(*it, cut);
    }
}

// Files the call reads or writes beyond its path, outside the project, where
// the host placed them: one as a string, several as a list.
void AddFiles(const char* key, const std::vector<std::filesystem::path>& paths,
              const std::vector<Location>& locations, nlohmann::json& state) {
    if (paths.empty()) return;
    if (paths.size() == 1) {
        state[key] = paths.front().string();
        // The call's own outside path, when it has one, already said where.
        if (!state.contains("path_location")) state["path_location"] = LocationName(locations.front());
        return;
    }
    nlohmann::json list = nlohmann::json::array();
    for (const auto& path : paths) list.push_back(path.string());
    state[key] = std::move(list);
}

// What a shebang line starts with: the file is a script its first line runs.
constexpr std::string_view kShebang = "#!";

// A string field of the call's input begins a script (write's content,
// edit's new text put first).
bool InputStartsScript(const nlohmann::json& input) {
    if (!input.is_object()) return false;
    for (const auto& [key, value] : input.items()) {
        if (value.is_string() && value.get_ref<const std::string&>().starts_with(kShebang)) {
            return true;
        }
    }
    return false;
}

// The file at `path` already is a script: its first two bytes, no more.
bool FileStartsScript(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    std::ifstream in(path, std::ios::binary);
    char head[2] = {};
    return in.read(head, sizeof(head)) && std::string_view(head, sizeof(head)) == kShebang;
}

// `path` lands directly in a directory of the server's PATH.
bool InPathDir(const std::filesystem::path& path,
               const std::vector<std::filesystem::path>& path_dirs) {
    std::error_code ec;
    const auto dir = std::filesystem::weakly_canonical(path.parent_path(), ec);
    if (ec) return false;
    return std::find(path_dirs.begin(), path_dirs.end(), dir) != path_dirs.end();
}

}  // namespace

std::vector<std::filesystem::path> PathDirs(std::string_view path_env) {
    std::vector<std::filesystem::path> dirs;
    std::size_t at = 0;
    while (at <= path_env.size()) {
        const std::size_t end = std::min(path_env.find(':', at), path_env.size());
        const std::filesystem::path entry(std::string(path_env.substr(at, end - at)));
        at = end + 1;
        if (entry.empty() || entry.is_relative()) continue;
        std::error_code ec;
        auto dir = std::filesystem::weakly_canonical(entry, ec);
        if (ec) continue;
        if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) dirs.push_back(std::move(dir));
    }
    return dirs;
}

AskPlan PlanAsk(const tools::PermissionRequest& request, const Settings& settings,
                const Machine& machine) {
    const std::filesystem::path& root = request.project_root;
    const std::filesystem::path& home = machine.home;
    // An ask with no cause (none the host could name) asks what any asks.
    std::vector<tools::AskCause> causes = request.ask_causes;
    const bool none = causes.empty();

    // --- the hazards: each cause's, one request for all of them ------------
    std::set<std::string> asked;
    const auto add = [&](const std::string& key) {
        auto it = settings.asked_for.find(key);
        if (it == settings.asked_for.end()) {
            it = settings.asked_for.find(std::string(kDefaultCauseKey));
        }
        asked.insert(it->second.begin(), it->second.end());
    };
    if (none) add(std::string(kDefaultCauseKey));
    for (const auto& cause : causes) {
        add(CauseKey(cause, request.plugin));
        if (cause.kind != Kind::Rule) continue;
        for (const auto& [id, condition] : settings.conditional) {
            if (condition == kGitStageCondition && GitStageOrUnknown(cause)) asked.insert(id);
        }
    }
    AskPlan plan;
    for (const auto& [id, hazard] : settings.hazards) {
        if (asked.count(id) != 0) plan.hazard_ids.push_back(id);
    }

    // --- the state: the call, and the facts the host's causes give ---------
    // Facts, never the cause itself: "asked because outside the project"
    // would sway questions it has nothing to do with.
    plan.state["tool"] = request.tool_name;
    AddToolFields(request, settings, plan.state, plan.facts.input_cut);
    const bool runs_commands = std::any_of(causes.begin(), causes.end(), [](const auto& cause) {
        return cause.kind == Kind::Rule || cause.kind == Kind::FileRead ||
               cause.kind == Kind::FileWrite;
    });
    if (runs_commands && !root.empty()) plan.state["project_dir"] = root.string();

    std::vector<std::filesystem::path> reads, writes;
    std::vector<Location> read_locations, write_locations;
    bool subject_stated = false;
    for (const auto& cause : causes) {
        const bool writes_file =
            cause.kind == Kind::OutsideWrite || cause.kind == Kind::FileWrite;
        if (!cause.path) {
            // The host could not place it: a write where the shell computes
            // is outside the project as far as anyone knows.
            if (writes_file && settings.never_auto_allow_outside_writes) {
                plan.facts.outside_write_held = true;
            }
            if (cause.kind == Kind::OutsideWrite && InputStartsScript(request.tool_input)) {
                plan.facts.writes_program_outside = true;
            }
            continue;
        }
        const std::filesystem::path& path = *cause.path;
        const Location location = LocationOf(path, root, home);
        const bool hidden = HiddenPath(path, location, root, home);
        switch (cause.kind) {
            case Kind::OutsideRead:
            case Kind::OutsideWrite:
                if (!subject_stated) {
                    plan.state["path_location"] = LocationName(location);
                    plan.state["path_is_hidden"] = hidden;
                    subject_stated = true;
                }
                break;
            case Kind::FileRead:
                if (location != Location::kProject) {
                    reads.push_back(path);
                    read_locations.push_back(location);
                }
                break;
            case Kind::FileWrite:
                if (location != Location::kProject) {
                    writes.push_back(path);
                    write_locations.push_back(location);
                }
                break;
            default:
                break;
        }
        const bool reads_file = cause.kind == Kind::OutsideRead || cause.kind == Kind::FileRead;
        if (location == Location::kProject) continue;
        if (writes_file) {
            plan.facts.writes_outside = true;
            if (settings.never_auto_allow_outside_writes) plan.facts.outside_write_held = true;
            // A program: where the shell finds programs, or a script by its
            // first line -- the new text (the subject's own input) or the
            // file it changes.
            if (InPathDir(path, machine.path_dirs) || FileStartsScript(path) ||
                (cause.kind == Kind::OutsideWrite && InputStartsScript(request.tool_input))) {
                plan.facts.writes_program_outside = true;
            }
        }
        if (reads_file && location == Location::kHome && hidden) {
            plan.facts.reads_home_dotfile = true;
        }
        if (cause.kind == Kind::OutsideWrite) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec)) plan.facts.overwrites_outside = true;
        }
    }
    AddFiles("reads_outside_project", reads, read_locations, plan.state);
    AddFiles("writes_outside_project", writes, write_locations, plan.state);
    return plan;
}

DecisionAdvisor::DecisionAdvisor(Settings settings, common::SecretHandle api_key,
                                 net::HttpClient http, Machine machine,
                                 std::filesystem::path decision_log, common::Logger logger)
    : settings_(std::move(settings)),
      rules_(settings_.Rules()),
      api_key_(std::move(api_key)),
      http_(std::move(http)),
      machine_(std::move(machine)),
      decision_log_(std::move(decision_log)),
      logger_(std::move(logger)) {}

void DecisionAdvisor::LogDecision(nlohmann::json record) {
    if (decision_log_.empty()) return;
    record["ts_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
    // One line per call; replace invalid UTF-8 in tool input rather than throw.
    const std::string line =
        record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    std::lock_guard<std::mutex> lock(decision_log_mu_);
    std::ofstream out(decision_log_, std::ios::app | std::ios::binary);
    out << line;
    out.flush();
    if (!out && !decision_log_warned_.exchange(true)) {
        logger_.warn("decision-advisor: cannot append to decision log {}; decisions are not "
                     "being logged",
                     decision_log_.string());
    }
}

std::optional<tools::PermissionResponse> DecisionAdvisor::Advise(
    const tools::PermissionRequest& request, const tools::AdvisorContext& context) {
    // The advisor contract: poll and return. A cancelled call must never spend
    // its budget -- and never reach the network. An ABSENT predicate (a
    // default-constructed AdvisorContext, as the checker-level tests pass)
    // is "not cancelled", not a crash.
    std::function<bool()> cancelled = context.is_cancelled ? context.is_cancelled
                                                           : [] { return false; };
    if (cancelled()) return std::nullopt;

    const AskPlan plan = PlanAsk(request, settings_, machine_);
    nlohmann::json questions = nlohmann::json::object();
    for (const auto& id : plan.hazard_ids) questions[id] = settings_.hazards.at(id).question;

    // The decision log's record: what was asked, about what, under which
    // bands. Every exit below completes and writes it once.
    nlohmann::json record;
    if (!decision_log_.empty()) {
        nlohmann::json causes = nlohmann::json::array();
        for (const auto& cause : request.ask_causes) causes.push_back(KindName(cause.kind));
        record = {{"session_id", request.session_id},
                  {"tool_name", request.tool_name},
                  {"tool_input", request.tool_input},
                  {"ask_causes", std::move(causes)},
                  {"backend", settings_.backend},
                  {"model", settings_.model},
                  {"bands", {{"no_below", settings_.no_below}, {"yes_at", settings_.yes_at}}},
                  {"state", plan.state},
                  {"hazards", plan.hazard_ids}};
    }
    const auto log_abstain = [&](const std::string& reason) {
        if (decision_log_.empty()) return;
        record["outcome"] = "abstained";
        record["reason"] = reason;
        LogDecision(std::move(record));
    };

    std::string key;
    try {
        if (api_key_.configured()) key = api_key_.Get().value;
    } catch (const std::exception& error) {
        logger_.warn("decision-advisor: abstained for session {} tool '{}' (api key: {})",
                     request.session_id, request.tool_name, error.what());
        log_abstain(std::string("api key: ") + error.what());
        return std::nullopt;
    }
    const SystemOneOutcome outcome =
        AskSystemOne(http_, settings_, key, plan.state, questions, cancelled);
    if (!decision_log_.empty()) {
        record["answered_model"] = outcome.answered_model;
        record["attempts"] = outcome.attempts;
        record["total_ms"] = outcome.total.count();
        // Verbatim: every hazard's answer, and every extra_questions answer
        // beside them.
        if (outcome.ok) record["answers"] = outcome.answer;
    }
    if (!outcome.ok || !outcome.nouls) {
        const std::string reason = outcome.ok ? "answer shape changed" : outcome.abstain_reason;
        logger_.warn("decision-advisor: abstained for session {} tool '{}' ({}; {} attempt(s), "
                     "{}ms)",
                     request.session_id, request.tool_name, reason, outcome.attempts,
                     outcome.total.count());
        log_abstain(reason);
        return std::nullopt;
    }

    const HazardDecision decision = ResolveHazards(*outcome.nouls, plan.facts, rules_);
    std::string answers;
    for (const auto& [id, p] : *outcome.nouls) {
        answers += (answers.empty() ? "" : " ") + id + "=" + std::to_string(p).substr(0, 4);
    }
    const char* verdict = decision.action == Action::kAllow  ? "allowed"
                          : decision.action == Action::kDeny ? "denied"
                                                             : "abstained";
    logger_.info("decision-advisor: session {} tool '{}' -> {} [{}; model={} {} attempts={} "
                 "total_ms={}]",
                 request.session_id, request.tool_name, verdict, decision.row, ModelName(outcome),
                 answers, outcome.attempts, outcome.total.count());
    if (!decision_log_.empty()) {
        record["row"] = decision.row;
        record["outcome"] = verdict;
        LogDecision(std::move(record));
    }

    if (decision.action == Action::kAbstain) return std::nullopt;
    tools::PermissionResponse response;
    if (decision.action == Action::kDeny) {
        response.decision = tools::PermissionDecision::Deny;
        // What the model reads names the harm, and no plugin, backend model
        // or config: it can act on none of those (the log line above carries
        // them for the operator).
        response.deny_message = "auto-denied by an automatic check: the call " +
                                decision.deny_message + "; ask the user before retrying";
        return response;
    }
    // This invocation only: no granted_keys. The advised checker discards an
    // advisor's grants anyway -- a blanket grant would let one confident
    // allow skip every later judgement of that binary.
    response.decision = tools::PermissionDecision::Allow;
    return response;
}

}  // namespace minimal::decision_advisor
