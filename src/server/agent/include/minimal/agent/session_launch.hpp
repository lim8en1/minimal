#pragma once

// Starting a top-level session: create, resume, or fork. The domain rules
// (default preset, project_root validation, row minting and rollback, advisor
// selection, model restore on resume, signal validation) live here; the RPC
// layer only converts its request and maps LaunchError onto a status.
//
// Stateless: every call takes the LaunchContext it needs, borrowed from the
// caller (the RPC service holds all of it for the process lifetime).

#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/tools/permission.hpp"

namespace minimal::tools {
class PermissionAdvisorRegistry;
}

namespace minimal::agent {

class SessionRegistry;
class SignalRouter;
class RoundGateRegistry;

// Why a launch was refused. The codes line up with the gRPC status the RPC
// layer answers with, but carry no gRPC dependency.
class LaunchError : public std::runtime_error {
public:
    enum class Code {
        kInvalidArgument,     // the request itself is malformed
        kFailedPrecondition,  // well-formed, but the server cannot honour it
        kNotFound,            // no such stored session
        kAlreadyExists,       // the session is already open
        kInternal,            // the store failed
    };
    LaunchError(Code code, const std::string& message, bool of_selection = false)
        : std::runtime_error(message), code_(code), of_selection_(of_selection) {}
    Code code() const { return code_; }
    // The request's agent/model selection was refused -- malformed, or the
    // session's construction (where they resolve) refused it -- not another
    // check of the request. What a remembered selection's fallback
    // (CreateSession) may retry without it.
    bool of_selection() const { return of_selection_; }

private:
    Code code_;
    bool of_selection_ = false;
};

struct LaunchContext {
    SessionRegistry& sessions;
    session::SessionDatabase& db;
    const config::SettingsConfig& settings;
    common::Logger& logger;
    const tools::PermissionAdvisorRegistry* advisors = nullptr;  // null: no advisor applies
    SignalRouter* signal_router = nullptr;         // null: signals are not offered
    // Who may receive plugin options: a plugin with a round gate. Null: none.
    const RoundGateRegistry* round_gates = nullptr;
};

// A new session (session_id empty) or a RESUME of a stored one (session_id
// set). A resume carries only session_id, run_mode, model, agent_preset,
// signals, max_steps, plugin_options and group: the stored row's name and
// project_root stand (a resume setting either is refused), and so do its
// agent_preset and model unless the resume names one.
struct LaunchRequest {
    std::string session_id;
    std::string name;
    std::string agent_preset;   // empty: settings.default_agent_preset
    std::string project_root;
    std::optional<tools::PermissionRunMode> run_mode;  // unset: the preset's own
    std::string model;          // raw "<provider>/<model>"; empty: none (a resume: the stored one)
    std::vector<std::string> signals;
    // Ceiling on tool rounds per turn, replacing the preset's `steps`; 0 = the
    // preset's. Per stream, like signals.
    int max_steps = 0;
    // Per-run plugin options: plugin name -> a JSON object as text. Per
    // stream, like signals; validated against the round gates.
    std::map<std::string, std::string> plugin_options;

    // --- creation only (a resume ignores origin and refuses
    // launched_by_session_id and retention_class; see `group`) ---
    // How the client started it: "headless" for `minimal run`, anything else
    // is interactive. Picks the retention default together with the link.
    std::string origin;
    // The session whose process launched this run; must exist.
    std::string launched_by_session_id;
    // An explicit retention class (--retention); must be defined.
    std::string retention_class;
    // A group reference (session_groups.hpp), `new:` included; "" = none.
    // On a resume: the session's own group (a no-op), or one it joins when
    // it is in none; `new:` and another group are refused.
    std::string group;

    // --- a resume only, and never from the wire ---
    // core.child_sessions reopening a stored child to continue its task:
    // the tools withheld from it (its starter's word, as at its start), and
    // whether settings' advisor applies (permissions.advisor_inherit -- a
    // child defaults to none). Unset: a person's resume.
    // A child's row records no group and no run options (it is no group
    // member of its own): its continuer's are what its task runs under, as
    // at a start.
    struct ChildResume {
        std::vector<std::string> withheld_tools;
        bool advisor = false;
        std::string group_id;
        nlohmann::json run_options = nlohmann::json::object();
    };
    std::optional<ChildResume> child;
};

struct ForkRequest {
    std::string source_session_id;
    std::string name;
    std::string instruction;    // the fork's first user turn; empty: none
    std::string model;          // raw "<provider>/<model>"; empty: the source's
    std::string agent_preset;   // empty: the source's
    std::optional<tools::PermissionRunMode> run_mode;
};

// Plugin options as CreateSessionRequest and the group RPCs carry them --
// plugin name -> a JSON object as text -- parsed into one object. Each must
// be for a plugin with a round gate, the only reader there is: an option
// nobody reads is a limit that silently does not apply. A key's null value is
// refused unless `allow_null` (a group change: null removes the key), and a
// plugin whose keys are all null needs no round gate -- a group's options for
// a plugin since disabled stay removable. A plugin with no keys is left out,
// whatever its name: it asks nothing of a reader.
// Throws LaunchError (kInvalidArgument).
nlohmann::json ParsePluginOptions(const RoundGateRegistry* round_gates,
                                  const std::map<std::string, std::string>& options,
                                  bool allow_null = false);

// Both return the session's row as stored after the launch. Throw LaunchError.
session::SessionSummary Launch(const LaunchContext& context, const LaunchRequest& request);
session::SessionSummary Fork(const LaunchContext& context, const ForkRequest& request);

}  // namespace minimal::agent
