#pragma once

#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/tools/permission.hpp"

namespace minimal::tools {

enum class PermissionDecision { Allow, Deny };

struct PermissionRequest {
    std::string session_id;
    std::string tool_name;
    std::string summary;  // one-line, human-readable, for the prompt
    // The plugin that owns the tool ("" for core's own tools): who the
    // prompt is about, since a tool name alone does not say.
    std::string plugin;
    nlohmann::json tool_input;
    // What this invocation reaches, and which session grants may be offered.
    // Empty grants means allow-once/deny are the only choices.
    PermissionDisclosure disclosure;
    // WHY this call asks: the rule that resolved it to Ask ("preset:
    // bash=ask", "pattern `git push *`=ask", "outside the project:
    // ..."). The operator's words, shown in the prompt: they may name the
    // config a rule is written in, and their shape is no contract.
    std::string reason{};
    // The same, as structure, for an advisor: every step of the gate that
    // resolved to ask (PermissionVerdict::ask_causes), never empty. A
    // non-tool subject (ToolExecutor::CheckSubject) carries one: Model when
    // its owner's model answered, Rule when the owner's default did.
    // Server-side only, like tool_input.
    std::vector<AskCause> ask_causes{};
    // The session's project root, resolved as the causes' paths are: what
    // tells a path inside the project from one outside it.
    std::filesystem::path project_root{};
};

// A decision, plus any grants the operator chose to remember for this session.
// Returning grants here rather than mutating shared state keeps the checker (and
// therefore the whole client round-trip) free of the grant store: ToolExecutor
// owns it, so the "what is remembered" rule lives in one place.
struct PermissionResponse {
    PermissionDecision decision = PermissionDecision::Deny;
    std::vector<std::string> granted_keys;  // must be keys from request.disclosure
    // Deny-only refinements; ToolExecutor ignores both on Allow. The message
    // is the operator's note to the model, carried into the denial result;
    // stop_turn ends the turn after this round (PreparedInvocation::stop_turn).
    // Default member initializers keep the existing `{decision, keys}`
    // aggregate inits clean under -Wmissing-field-initializers.
    std::string deny_message{};
    bool stop_turn = false;
};

// How a check waiting on its human ends without one: the unit's grants came
// to cover its ask meanwhile -- a prompt in another session of the unit
// minted what this one needs (ToolExecutor watches for that). One per check.
// Thread-safe: Release comes from the granting session's worker, while the
// checker waits on its own.
class PermissionRelease {
public:
    // The waiting checker's side, once its question is out: `answer` ends the
    // wait as an allow that grants nothing. Runs at once when the release
    // came first. Disarm before what `answer` borrows goes away: from then on
    // Release does nothing, and an `answer` running meanwhile has finished.
    // `answer` runs under this object's lock: it must not block or call back
    // into it.
    void Arm(std::function<void()> answer) {
        std::lock_guard lock(mutex_);
        if (done_) return;
        if (released_) {
            done_ = true;
            answer();
            return;
        }
        answer_ = std::move(answer);
    }
    void Disarm() {
        std::lock_guard lock(mutex_);
        answer_ = nullptr;
        done_ = true;
    }

    // ToolExecutor's side: the ask is covered now. Ends the wait if it is
    // armed; else the checker finds it released before it asks.
    void Release() {
        std::lock_guard lock(mutex_);
        if (done_) return;
        released_ = true;
        if (answer_) {
            done_ = true;
            const std::function<void()> answer = std::move(answer_);
            answer_ = nullptr;
            answer();
        }
    }
    bool released() const {
        std::lock_guard lock(mutex_);
        return released_;
    }

private:
    mutable std::mutex mutex_;
    std::function<void()> answer_;
    bool released_ = false;
    bool done_ = false;   // answered through the release, or disarmed
};

// Blocks the calling (session worker) thread until answered.
//
// That only works because of the three-thread-per-session topology: the gRPC
// handler thread keeps reading, so the response that unblocks this call can
// actually arrive. An implementation that blocked the reading thread would
// deadlock on the first gated tool call.
class PermissionChecker {
public:
    virtual ~PermissionChecker() = default;
    virtual PermissionResponse check(const PermissionRequest& request) = 0;

    // check(), for an ask the unit's grants may come to cover while it waits:
    // `release` then ends the wait as an allow that grants nothing, and the
    // question leaves every client. The default waits it out -- a checker
    // that answers at once has no wait to end.
    virtual PermissionResponse check_releasable(const PermissionRequest& request,
                                                PermissionRelease& release) {
        (void)release;
        return check(request);
    }
};

}  // namespace minimal::tools
