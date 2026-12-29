#pragma once

// The signal-channel protocol between the mcp plugin and a channel server:
// the capability the plugin detects at initialize, and the notification it
// decodes here (ParseSignalNotification) and hands to core.signals'
// DeliverExternal. Core's router never sees this wire, only decoded frames.
//
// The wire contract, v1:
//   - a channel server declares experimental capability "minimal/signal" in
//     its initialize result;
//   - it pushes notifications on "notifications/minimal/signal" with params
//     { signal: string, content: string, meta?: map<string,string> };
//   - `signal` and `meta` KEYS must match [a-z0-9._-] (config::
//     IsValidSignalName): a bad signal name drops the notification with a
//     log line, a bad meta key silently drops that key -- the same leniency
//     split Claude's channels apply to attributes;
//   - no acks, fire-and-forget: delivery to a session with no matching
//     subscription is a logged drop, never an error back to the server.
// `content` is untrusted text in every mode; the router wraps it in a
// <signal> tag so the model can tell source and provenance.

#include <map>
#include <string>
#include <string_view>

namespace minimal::mcp {

inline constexpr const char* kSignalCapability = "minimal/signal";
inline constexpr const char* kSignalNotificationMethod = "notifications/minimal/signal";

// One decoded notifications/minimal/signal frame: what the router's
// DeliverExternal takes. `meta` keeps only string values; key filtering (the
// charset, the reserved provenance names) is the router's job.
struct SignalFrame {
    std::string signal;
    std::string content;
    std::map<std::string, std::string> meta;
};

// Decodes one JSON-RPC line a channel server wrote. True with `frame` filled
// for a signal notification. False otherwise: `error` stays EMPTY for a frame
// that is simply not a signal (another MCP notification -- the server's own
// business, ignored silently) and says why for a malformed one (not JSON or
// nested too deeply, a non-string method, no params, missing string
// signal/content), which the caller logs and drops.
// Never throws.
bool ParseSignalNotification(const std::string& raw, SignalFrame& frame, std::string& error);

}  // namespace minimal::mcp
