#pragma once

// Turn gates: plugins that may REJECT a turn's prompt before anything of it is
// persisted or sent to a provider -- the in-process counterpart of the
// core.user_prompt_submit hook (a shell action), for a plugin whose verdict
// depends on the session's effective preset.
//
// Reachable from the plugin ABI: minimal_plugin_register_turn_gates
// (plugin_abi.h). The node plugin -- a preset's input contract, checked
// against the input_schema its options declare -- is the first consumer; nothing
// here knows about it.
//
// WHERE: on the session worker at turn start, AFTER the per-turn preset
// override is applied (so `--agent X` on a resumed session is gated by X,
// and the request says whether X continues the session's last turn),
// for typed turns with a prompt only -- the same scope as the hook veto (a
// seeded turn, a child's task, is another model's formulation; a seedless
// wake carries no prompt). A person's turn in a child session's tab is a
// typed turn like any other. A rejection persists nothing, emits an error carrying the reason,
// and completes the turn with StopReason::Rejected.
//
// User text that lands in a running turn is asked too, at the boundary flush
// that would land it (SessionContext::steer_gate) -- text a person steers in,
// and any other user-text message flushed there, the hook veto's scope -- as
// a continuation: continues_session is true and the preset is the running
// turn's. A rejection drops that message only, with the reason on the wire;
// the turn goes on.
//
// A gate may also REPLACE the prompt a task starts with: the node plugin
// renders its validated JSON input through the preset's input template.
// The replacement is what the turn persists and sends, as the gate wrote it:
// no @-mention expansion (a person typed the input, not the text the gate made
// of it, and a value holding "@path" must not read a file). Only a prompt
// that starts a task is replaced: on a continuation (continues_session, a
// steered message included) core ignores a replacement.
//
// CONTRACT for implementers:
//   - Check() runs synchronously on the session worker; keep it local and
//     cheap (no network, no provider calls).
//   - An empty verdict passes. A rejection rejects; it is shown to the client
//     verbatim. A prompt replaces the one sent, and later gates are asked
//     about the replacement: they guard what runs.
//   - Throwing FAILS CLOSED: the turn is rejected naming the plugin. A gate
//     guards a contract, and a broken guard must not wave input through.
//   - Gates run in registration (plugins.json load) order; the first
//     rejection wins and later gates are not asked.

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/preset_fwd.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::agent {

struct TurnGateRequest {
    std::string session_id;
    // The preset this turn runs under (a per-turn override included).
    const AgentPreset& preset;
    // The prompt as the client sent it, before @-mention expansion -- or as
    // an earlier gate replaced it (TurnGateVerdict::prompt).
    const std::string& prompt;
    // The turn continues the session's task: it has a history, and its last
    // turn ran under this same preset (`minimal run --resume <id> ...`, a
    // follow-up in the TUI). False for a session's first turn and for a turn
    // under a different preset (a per-turn --agent, an /agent switch). A gate
    // guarding a task's INPUT can pass a continuation: its input was checked
    // when the task started.
    bool continues_session = false;
    // The state the preset bound for THIS gate's plugin
    // (config/preset_state.hpp), set by the registry per gate; null when it
    // bound none.
    const void* preset_state = nullptr;
};

// A gate's answer. Neither set: the prompt passes as sent.
struct TurnGateVerdict {
    // Set: the turn is rejected with this reason; `prompt` is not read.
    std::optional<std::string> rejection;
    // Set: the task starts with this prompt instead of the one sent.
    std::optional<std::string> prompt;
};

class TurnGate {
public:
    virtual ~TurnGate() = default;
    virtual TurnGateVerdict Check(const TurnGateRequest& request) = 0;
};

// Additive: every plugin may register any number of gates.
class TurnGateRegistry {
public:
    explicit TurnGateRegistry(common::Logger& logger);

    TurnGateRegistry(const TurnGateRegistry&) = delete;
    TurnGateRegistry& operator=(const TurnGateRegistry&) = delete;

    // Attribution window, the loader's shape for every registry.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load). A gate registered outside an
    // attribution window is attributed to "core".
    void Register(std::shared_ptr<TurnGate> gate);

    // Registration-time rollback for a plugin whose hook threw.
    void RemoveByAttribution(std::string plugin_name);
    std::size_t CountOwnedBy(const std::string& plugin_name) const;

    // The first rejection; else the prompt as the gates replaced it (unset
    // when none did, and always on a continuation); empty when every gate
    // passes the prompt as sent.
    TurnGateVerdict Check(const TurnGateRequest& request) const;

private:
    struct Entry {
        std::string plugin;
        std::shared_ptr<TurnGate> gate;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    common::Logger& logger_;
};

}  // namespace minimal::agent
