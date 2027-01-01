#pragma once

// Round gates: plugins that may REFUSE a provider request before it is sent
// -- a spend ceiling, say: once the run has spent its budget, the next
// request must not go out. Core owns the stop: no request is sent, the turn
// ends at a clean boundary (the transcript is paired; nothing is cut), an
// error carrying the reason reaches the client, and the turn ends
// StopReason::Guarded.
//
// Reachable from the plugin ABI: minimal_plugin_register_round_gates
// (plugin_abi.h). The cost-tracker plugin's budget is the first consumer;
// nothing here knows about money.
//
// WHERE: on the session worker, once per ROUND of every turn -- subagents'
// included; the first request of a turn as well as each one after a tool
// round -- before anything the round spends: its compaction, its final-round
// notice, its request. Not asked again for that round's retries of a FAILED
// request (unbilled), nor for the overflow recovery a refused-as-too-large
// request triggers inside the round. (A turn gate, turn_gate.hpp, is asked
// once per top-level prompt; a stream guard, stream_guard.hpp, watches a
// response while it streams.)
//
// CONTRACT for implementers:
//   - Check() runs synchronously on the session worker, once per round;
//     keep it local and cheap (no network, no provider calls).
//   - nullopt passes. A RoundRefusal refuses: its reason is shown to the
//     client, and its code -- when the plugin gives one -- is the stable,
//     machine-readable id of why ([a-z0-9_]+, at most 48 characters; core drops a malformed one).
//   - Throwing FAILS CLOSED: the request is refused naming the plugin. A gate
//     guards a limit, and a broken guard must not wave spending through.
//   - Gates run in registration (plugins.json load) order; the first refusal
//     wins and later gates are not asked.
//   - `turn_rounds` is authoritative for THIS session's running turn: session
//     observers run on their own thread and may not have seen the latest
//     round yet when the next request is gated. `turn` names that turn
//     (RoundUsage::turn), so a gate summing what observers recorded can
//     leave out exactly the rounds `turn_rounds` replaces -- and keep an
//     earlier turn whose completion the observers have not processed yet.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/session_observer.hpp"
#include "minimal/common/logger.hpp"

namespace minimal::agent {

struct RoundGateRequest {
    std::string session_id;
    // The session that launched this one ("" when nothing did), and the top
    // of the unit it runs in (itself when it tops one): what a limit on "the
    // run, its child sessions included" is keyed by. depth is how far under
    // that top it sits (0 = the top itself).
    std::string launched_by_session_id;
    std::string root_session_id;
    int depth = 0;
    // The request's model id: the providers.json `models` key, no provider
    // prefix -- the name the backend is sent and usage is reported under.
    std::string model;
    // The provider the request goes to (TurnSummary::provider).
    RequestProvider provider;
    // 1-based: this request's position in the running turn.
    int round = 1;
    // The running turn's identity (RoundUsage::turn).
    std::uint64_t turn = 0;
    // This session's provider rounds so far in the running turn, oldest first.
    const std::vector<RoundUsage>& turn_rounds;
    // The request's input size as the request builder sizes it (the token
    // counter's figure or the last reported occupancy, whichever is larger;
    // nullopt when neither is known: no counter and no report yet) and the
    // output cap it will carry (nullopt when none) -- both estimates until the
    // response reports usage.
    std::optional<std::int64_t> estimated_input_tokens;
    std::optional<int> max_output_tokens;
    // This plugin's run options (CreateSessionRequest.plugin_options): a JSON
    // object, or null when the run named none for it.
    const nlohmann::json& options;
};

struct RoundRefusal {
    // Why, for the user.
    std::string reason;
    // A stable id the plugin owns for this kind of refusal ("" = none): what
    // a script branches on instead of the prose ([a-z0-9_]+, at most 48 characters;
    // core drops a malformed one).
    std::string code;
};

class RoundGate {
public:
    virtual ~RoundGate() = default;
    virtual std::optional<RoundRefusal> Check(const RoundGateRequest& request) = 0;
};

// Additive: every plugin may register any number of gates.
class RoundGateRegistry {
public:
    explicit RoundGateRegistry(common::Logger& logger);

    RoundGateRegistry(const RoundGateRegistry&) = delete;
    RoundGateRegistry& operator=(const RoundGateRegistry&) = delete;

    // Attribution window, the loader's shape for every registry.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load). A gate registered outside an
    // attribution window is attributed to "core".
    void Register(std::shared_ptr<RoundGate> gate);

    // Registration-time rollback for a plugin whose hook threw.
    void RemoveByAttribution(std::string plugin_name);
    std::size_t CountOwnedBy(const std::string& plugin_name) const;

    struct Refusal {
        std::string plugin;
        std::string reason;
        std::string code;  // RoundRefusal::code, "" when none (or not valid)
    };

    // The first refusal, or nullopt when every gate passes. `run_options` is
    // the session's plugin_options object (plugin name -> object); each gate
    // sees its own plugin's entry as `options`. `request.options` is ignored.
    std::optional<Refusal> Check(const RoundGateRequest& request,
                                 const nlohmann::json& run_options) const;

private:
    struct Entry {
        std::string plugin;
        std::shared_ptr<RoundGate> gate;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    common::Logger& logger_;
};

}  // namespace minimal::agent
