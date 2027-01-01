#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/common/secret_handle.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/tools/permission_advisor.hpp"

#include "decision.hpp"
#include "settings.hpp"

namespace minimal::decision_advisor {

// What one ask puts to the decision model, built from the host's ask causes
// (tools::AskCause): the hazards asked, the state they are asked about, and
// the code facts the truth table reads beside the answers. Pure: no network.
struct AskPlan {
    std::vector<std::string> hazard_ids;  // in Settings::hazards order
    nlohmann::json state;
    AskFacts facts;
};

// Where the server runs, as the host resolves paths (canonical). `home`:
// what tells a home path from any other outside the project. `path_dirs`:
// the server's PATH, where a written file is a program the shell runs.
struct Machine {
    Machine(std::filesystem::path home_dir = {},  // NOLINT: a home alone is a machine
            std::vector<std::filesystem::path> program_dirs = {})
        : home(std::move(home_dir)), path_dirs(std::move(program_dirs)) {}
    std::filesystem::path home;
    std::vector<std::filesystem::path> path_dirs;
};

// The directories of a PATH value, canonical, in order, once each. An empty
// or relative entry is left out: it names the working directory of whatever
// runs, not a place a write lands.
std::vector<std::filesystem::path> PathDirs(std::string_view path_env);

AskPlan PlanAsk(const tools::PermissionRequest& request, const Settings& settings,
                const Machine& machine);

// The advisor: answers an Ask by asking a decision model atomic hazard
// questions about the call and combining the answers in a truth table
// (decision.hpp). Everything dangerous stays substrate-side -- this class is
// consulted only after the mode lattice, the precedence chains, the subagent
// ceilings and the run modes have resolved a call to Ask, and ToolExecutor
// re-filters whatever grants it returns against the disclosure. It can only
// narrow what reaches a person.
//
// Advise runs off the session worker on the checker's advise thread; it polls
// is_cancelled (before every HTTP attempt and during every backoff sleep) and
// returns promptly, per the advisor contract. Owned values only: the request
// arrives by value into a thread that may be detached and outlive the session.
class DecisionAdvisor : public tools::PermissionAdvisor {
public:
    // `api_key` is read per Advise call; one that does not resolve abstains.
    // `machine` as PlanAsk takes it. `decision_log` empty = no decision log
    // (Settings::debug_decision_logging); otherwise every judged call
    // appends one JSON line there.
    DecisionAdvisor(Settings settings, common::SecretHandle api_key, net::HttpClient http,
                    Machine machine, std::filesystem::path decision_log = {},
                    common::Logger logger = common::DefaultLogger());

    // nullopt = abstain: the human decides. A decisive Allow is for this
    // invocation only -- no granted keys: a blanket grant would let one
    // confident allow skip every later judgement of that binary. A decisive
    // Deny carries the message the model reads, naming the harm.
    std::optional<tools::PermissionResponse> Advise(const tools::PermissionRequest& request,
                                                    const tools::AdvisorContext& context) override;

private:
    // Appends `record` to decision_log_ (no-op when empty). Advise runs on
    // concurrent advise threads, abandoned ones included, hence the lock; a
    // write failure warns once and never touches the decision.
    void LogDecision(nlohmann::json record);

    Settings settings_;
    HazardRules rules_;
    common::SecretHandle api_key_;
    net::HttpClient http_;
    Machine machine_;
    std::filesystem::path decision_log_;
    std::mutex decision_log_mu_;
    std::atomic<bool> decision_log_warned_{false};
    common::Logger logger_;
};

}  // namespace minimal::decision_advisor
