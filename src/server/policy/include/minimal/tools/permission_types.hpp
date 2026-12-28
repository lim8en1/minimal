#pragma once

// The permission vocabulary a tool speaks (tool.hpp): the modes, the run
// modes that fold over them, and what an invocation discloses for a prompt.
// Apart from permission.hpp, whose policy and rule structs change far more
// often than these, so a tool header does not recompile with every rule edit.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace minimal::tools {

// --- Consent scoping ---------------------------------------------------------
//
// A tool may disclose what an invocation will actually reach, so an `Ask` prompt
// can offer session-scoped grants ("allow /usr/bin/make * this session") instead
// of asking about every invocation. This is a prompt-fatigue mechanism, NOT a
// security boundary: a grant is blanket permission for that key, and for bash a
// disclosure is a lower bound (`find . | xargs rm` names find and xargs, never
// rm). Nothing here constrains what a tool can do -- the permission mode does.
struct GrantOffer {
    std::string key;    // stable, e.g. "bash:/usr/bin/make" -- what gets remembered
    std::string label;  // human-facing, e.g. "/usr/bin/make *"
};

struct PermissionDisclosure {
    std::string summary;             // one line for the prompt
    std::vector<GrantOffer> grants;  // what could be named; may be a lower bound
    // False when the invocation cannot be named at all (bash: `eval "$X"`, `$X
    // args`). Such a disclosure can never satisfy the grant conjunction -- see
    // ToolExecutor::SatisfiedByGrants for why that is a logic requirement rather
    // than a policy judgement about which programs are dangerous.
    bool complete = true;
    // What the call will change, shown before the operator answers (a
    // write's content, an edit's old and new text): lines prefixed "+ " and
    // "- ", or free text. Display only, never parsed; empty = nothing to show.
    std::string preview = {};
};

// Ordered: Deny < Ask < Allow. The ordering is the point -- most_restrictive() is
// the lattice meet, and several composition rules depend on it.
enum class PermissionMode { AlwaysDeny = 0, Ask = 1, AlwaysAllow = 2 };

// Config spellings: "allow" | "ask" | "deny". One table per enum
// (permission.cpp) serves both directions; the *_from_name lookups return
// nullopt for an unknown spelling, and callers turn that into their
// user-facing error.
std::string_view mode_name(PermissionMode mode);
std::optional<PermissionMode> mode_from_name(std::string_view name);
// Every spelling, in table order -- a config form's choices.
std::vector<std::string_view> mode_names();

// allow+ask = ask, ask+deny = deny, deny+allow = deny.
constexpr PermissionMode most_restrictive(PermissionMode a, PermissionMode b) {
    return (static_cast<int>(a) < static_cast<int>(b)) ? a : b;
}

// Least to most permissive.
enum class PermissionRunMode { AllowOnly, Normal, Bypass };

// Bypass    -> base's Allow/Deny pass through; base's Ask becomes Allow. Bypass
//              answers prompts on the operator's behalf; it never overrides a
//              configured or preset Deny (a plan agent's write deny, a dotenv
//              pattern still hold).
// AllowOnly -> base's Allow/Deny pass through; base's Ask becomes Deny, so a
//              non-interactive run auto-denies instead of blocking forever on a
//              human who was never attached.
// Normal    -> base unchanged.
constexpr PermissionMode apply_run_mode(PermissionMode base, PermissionRunMode run_mode) {
    switch (run_mode) {
        case PermissionRunMode::Bypass:
            return base == PermissionMode::Ask ? PermissionMode::AlwaysAllow : base;
        case PermissionRunMode::AllowOnly:
            return base == PermissionMode::Ask ? PermissionMode::AlwaysDeny : base;
        case PermissionRunMode::Normal:
            break;
    }
    return base;
}

// The narrower of two run modes: a per-turn borrow may narrow the session's
// run mode, never widen it.
constexpr PermissionRunMode clamp_run_mode(PermissionRunMode current, PermissionRunMode requested) {
    return (static_cast<int>(requested) < static_cast<int>(current)) ? requested : current;
}

// "normal" | "bypass" | "allow-only".
std::string_view run_mode_name(PermissionRunMode mode);
std::optional<PermissionRunMode> run_mode_from_name(std::string_view name);
std::vector<std::string_view> run_mode_names();

}  // namespace minimal::tools
