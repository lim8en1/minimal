#pragma once

// Round guards: plugins that watch a turn's TOOL ROUNDS and may stop the turn
// between them -- a model stuck making the same call, getting the same result,
// round after round, bills a full provider request per round until a `steps`
// ceiling or a wall clock ends it. A stream guard (stream_guard.hpp) cannot
// see it: the loop lives in tool_use blocks, and each response on its own is
// short and well-formed. Core owns the stop: the round that tripped is
// answered and persisted as usual, no provider call follows, an error
// carrying the reason reaches the client, and the turn ends
// StopReason::Guarded.
//
// Reachable from the plugin ABI: minimal_plugin_register_round_guards
// (plugin_abi.h). The repetition-guard plugin is the first consumer; nothing
// here knows about it.
//
// CONTRACT for implementers:
//   - Begin() is asked once per turn (a subagent's turn included) and returns
//     that turn's guard, or null to sit it out. State that spans rounds lives
//     in the guard; a new turn starts clean.
//   - OnRound() runs synchronously on the session worker after every tool
//     round's results are in, before they are committed. Once per round, not
//     per delta, but still on the turn's critical path: no I/O, no locks
//     another thread holds. Inputs and results can be large (a file write, a
//     long output): hash them rather than keep copies.
//   - A round that ends the turn anyway -- deny-and-stop, or a tool's
//     structured result or failure -- ends it for that reason and is not
//     shown to the guards.
//   - nullopt carries on. A RoundStop ends the turn after this round; later
//     rounds of the turn are never shown to any guard.
//   - Throwing FAILS OPEN: that guard is dropped for the rest of the turn and
//     the turn goes on. A guard catches a misbehaving model; a broken guard
//     must not break every turn.
//   - Guards run in registration (plugins.json load) order; the first stop
//     wins.

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"

namespace minimal::agent {

struct RoundGuardTurn {
    std::string session_id;
};

// One call of a round and its result, as the model will read them. Views:
// valid only for the duration of OnRound().
struct RoundCall {
    // The call's id. Unique per call, and a capped result names its spill
    // file after it ("saved at .../<id>.result.txt"): mask it in `result` to
    // compare results across rounds.
    std::string_view id;
    std::string_view name;
    const nlohmann::json& input;
    bool is_error = false;
    // The result's whole content (tool results are text only), after the
    // per-result ceiling but before the round's results are cut to share the
    // room left in the window -- that share shrinks as the context grows, so
    // the same output would read differently round to round.
    std::string_view result;
};

struct RoundStop {
    // Why, for the user: shown after "the turn was stopped".
    std::string reason;
    // A stable id the plugin owns for this kind of stop ("" = none):
    // [a-z0-9_]+, at most 48 characters; core drops a malformed one.
    std::string code;
};

class RoundGuard {
public:
    virtual ~RoundGuard() = default;
    // The round's calls in the order the model made them.
    virtual std::optional<RoundStop> OnRound(std::span<const RoundCall> calls) = 0;
};

class RoundGuardFactory {
public:
    virtual ~RoundGuardFactory() = default;
    virtual std::unique_ptr<RoundGuard> Begin(const RoundGuardTurn& turn) = 0;
};

// One turn's guards, from RoundGuardRegistry::Begin.
class RoundGuardSet {
public:
    struct Stop {
        std::string plugin;
        RoundStop stop;
    };

    bool empty() const { return guards_.empty(); }
    // The first guard's stop for this round; a throwing guard is dropped.
    std::optional<Stop> OnRound(std::span<const RoundCall> calls);

private:
    friend class RoundGuardRegistry;
    struct Active {
        std::string plugin;
        std::unique_ptr<RoundGuard> guard;
    };
    std::vector<Active> guards_;
    std::string session_id_;
    common::Logger* logger_ = nullptr;
};

// Additive: every plugin may register any number of guard factories.
class RoundGuardRegistry {
public:
    explicit RoundGuardRegistry(common::Logger& logger);

    RoundGuardRegistry(const RoundGuardRegistry&) = delete;
    RoundGuardRegistry& operator=(const RoundGuardRegistry&) = delete;

    // Attribution window, the loader's shape for every registry.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load). A factory registered outside
    // an attribution window is attributed to "core".
    void Register(std::shared_ptr<RoundGuardFactory> factory);

    // Registration-time rollback for a plugin whose hook threw.
    void RemoveByAttribution(const std::string& plugin_name);
    std::size_t CountOwnedBy(const std::string& plugin_name) const;

    // The guards for one turn. A factory that throws sits the turn out (fails
    // open, logged).
    RoundGuardSet Begin(const RoundGuardTurn& turn) const;

private:
    struct Entry {
        std::string plugin;
        std::shared_ptr<RoundGuardFactory> factory;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    common::Logger& logger_;
};

}  // namespace minimal::agent
