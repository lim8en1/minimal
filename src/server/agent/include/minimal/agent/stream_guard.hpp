#pragma once

// Stream guards: plugins that watch a response AS IT STREAMS and may cut it
// off -- a model stuck repeating itself streams, and bills, until max_tokens
// with nothing in the response saying it went wrong. Core owns the cut: the
// request is aborted, not retried (the same request goes wrong the same way),
// the stored message keeps what the guard says to keep, an error carrying the
// reason reaches the client, and the turn ends StopReason::Guarded.
//
// Reachable from the plugin ABI: minimal_plugin_register_stream_guards
// (plugin_abi.h). The repetition-guard plugin is the first consumer; nothing
// here knows about it.
//
// CONTRACT for implementers:
//   - Begin() is asked once per agent-loop provider request (every retry is
//     a fresh response) and returns that request's guard, or null to sit it
//     out. Compaction's summary requests are not guarded: they stream to no
//     client and have their own size bound.
//   - OnDelta() runs synchronously on the session worker for every text and
//     thinking delta -- the hottest path there is. Keep it cheap: no I/O, no
//     locks another thread holds.
//   - nullopt carries on. A StreamStop cuts the response off; later deltas of
//     that request are never shown to any guard.
//   - Throwing FAILS OPEN: that guard is dropped for the rest of the request
//     and the response goes on. A guard catches a misbehaving model; a broken
//     guard must not break every turn. A StreamStop::trim that throws keeps
//     the block as streamed; the turn still ends Guarded.
//   - Guards run in registration (plugins.json load) order; the first stop
//     wins.

#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/common/logger.hpp"

namespace minimal::agent {

struct StreamGuardRequest {
    std::string session_id;
    // The request's model as the backend knows it (the preset's model key,
    // the id sent on the wire) -- not the "<provider>/<model>" reference.
    std::string model;
};

enum class StreamChannel { kText, kThinking };

struct StreamStop {
    // Why, for the user: shown after "the response was cut off".
    std::string reason;
    // Rewrites the cut block -- the newest block of the channel that tripped
    // -- before it is stored: the stored message is what the model reads
    // back next turn. Null keeps it as streamed. A thinking block it rewrites
    // loses its producer and provider_data (a signature over the text as
    // streamed no longer matches) and is not replayed. Only
    // the stored copy changes: the deltas before the trip were already
    // streamed to the client, so the live view keeps them until the
    // transcript is next loaded -- by design, the trim is for the model.
    std::function<void(std::string&)> trim;
    // A stable id the plugin owns for this kind of stop ("" = none):
    // [a-z0-9_]+, at most 48 characters; core drops a malformed one.
    std::string code;
};

class StreamGuard {
public:
    virtual ~StreamGuard() = default;
    virtual std::optional<StreamStop> OnDelta(StreamChannel channel, std::string_view delta) = 0;
};

class StreamGuardFactory {
public:
    virtual ~StreamGuardFactory() = default;
    virtual std::unique_ptr<StreamGuard> Begin(const StreamGuardRequest& request) = 0;
};

// One provider request's guards, from StreamGuardRegistry::Begin.
class StreamGuardSet {
public:
    struct Stop {
        std::string plugin;
        StreamChannel channel = StreamChannel::kText;
        StreamStop stop;
    };

    bool empty() const { return guards_.empty(); }
    // The first guard's stop for this delta; a throwing guard is dropped.
    std::optional<Stop> OnDelta(StreamChannel channel, std::string_view delta);

private:
    friend class StreamGuardRegistry;
    struct Active {
        std::string plugin;
        std::unique_ptr<StreamGuard> guard;
    };
    std::vector<Active> guards_;
    std::string session_id_;
    common::Logger* logger_ = nullptr;
};

// Additive: every plugin may register any number of guard factories.
class StreamGuardRegistry {
public:
    explicit StreamGuardRegistry(common::Logger& logger);

    StreamGuardRegistry(const StreamGuardRegistry&) = delete;
    StreamGuardRegistry& operator=(const StreamGuardRegistry&) = delete;

    // Attribution window, the loader's shape for every registry.
    void SetAttribution(std::string plugin_name);
    void ClearAttribution();

    // Startup-only in production (plugin load). A factory registered outside
    // an attribution window is attributed to "core".
    void Register(std::shared_ptr<StreamGuardFactory> factory);

    // Registration-time rollback for a plugin whose hook threw.
    void RemoveByAttribution(const std::string& plugin_name);
    std::size_t CountOwnedBy(const std::string& plugin_name) const;

    // The guards for one provider request. A factory that throws sits the
    // request out (fails open, logged).
    StreamGuardSet Begin(const StreamGuardRequest& request) const;

private:
    struct Entry {
        std::string plugin;
        std::shared_ptr<StreamGuardFactory> factory;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    std::string attribution_;
    common::Logger& logger_;
};

}  // namespace minimal::agent
