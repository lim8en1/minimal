#pragma once

// What a plugin may ask of a session's permission gate (the /permissions
// command: explain, list and revoke grants), and the gate's verdict types --
// split out of tool_executor.hpp so the SDK names the contract, not the
// executor (ToolExecutor implements it; it stays core-internal).

#include <cstddef>
#include <optional>
#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/config/preset_state.hpp"
#include "minimal/tools/fwd.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_types.hpp"

namespace minimal::tools {

// The gate's answer for one call, before any prompt.
struct PermissionVerdict {
    PermissionMode mode = PermissionMode::Ask;
    // The rule that decided, in the operator's words (the prompt, the log,
    // /permissions): may name the config file or preset it is written in.
    std::string reason;
    // False when an operator-written `ask` pattern matched: that Ask always
    // reaches the checker, grants or not.
    bool ask_grantable = true;
    // The confinement classification the out-of-workdir fold used, for
    // Execute's re-check. checked=false when the fold never ran.
    bool confinement_checked = false;
    bool inside_project_root = false;
    // `reason` in the model's words (a denial's tool result): never names
    // configuration (docs/PLUGINS.md "What a tool tells the model"). Last,
    // so positional initialisers of the fields above keep their meaning.
    std::string model_reason;
    // Where the call's path resolved when the fold ran (empty: unchecked or
    // unresolvable): Execute refuses a call whose path resolves elsewhere by
    // then -- or resolves at all, when it did not -- whichever side of the
    // project root both are on; one approved inside that no longer resolves
    // is refused too. A call the fold did not check is not re-checked.
    std::filesystem::path confined_path;
    // When `mode` is Ask: every step that resolved to ask, in the order the
    // gate took them (AskCause). Empty for any other mode.
    std::vector<AskCause> ask_causes{};
};

// A plugin's request to gate something that is not a tool call (an inbound
// signal, a resource read): see ToolExecutor::CheckSubject.
struct SubjectCheck {
    std::string owner;
    PermissionSubject subject;
    std::string summary;  // the prompt line
    PermissionMode default_mode = PermissionMode::Ask;
};
struct SubjectVerdict {
    bool allowed = false;
    std::string why;
};

class PermissionInspector {
public:
    virtual ~PermissionInspector() = default;

    // Explain by tool name, for the /permissions dry run: nullopt when no such
    // tool is registered. `grants_satisfy` (optional) reports whether the
    // grants held right now would answer a resulting Ask without a prompt.
    // `preset_states` (optional) is the session preset's plugin states: given,
    // they replace ctx's, and the tool's own plugin's state is taken from
    // them, as the live gate does (a Disclose may read it).
    // SESSION WORKER ONLY: it reads the grant set calls mutate.
    virtual std::optional<PermissionVerdict> Explain(
        const std::string& tool_name, const nlohmann::json& input, const ToolContext& ctx,
        bool* grants_satisfy = nullptr,
        const config::PresetStates* preset_states = nullptr) const = 0;

    // The grants held for the session's unit (every session of it shares
    // them), sorted; and their revocation (one -- true if it was held -- or
    // all), for the whole unit.
    virtual std::vector<std::string> granted_keys() const = 0;
    virtual bool RevokeGrant(const std::string& key) = 0;
    virtual std::size_t RevokeAllGrants() = 0;

    virtual PermissionRunMode run_mode() const = 0;
    virtual const PermissionPolicy& policy() const = 0;
    virtual const PermissionModels& permission_models() const = 0;
};

}  // namespace minimal::tools
