#pragma once

// Client policy: reaching the server (the spawn, the probe, the channel
// connect). Every value here is a judgment call, not a fact or a derivation,
// and states why it is what it is. See ARCHITECTURE.md "Policy constants". The
// client's policy is one file per topic, so a new constant recompiles only the
// code that reads its topic.

#include <chrono>

namespace minimal::client {

// --- server connection ----------------------------------------------------------

// The gRPC handshake with a server whose socket already accepted a raw
// connect: a live server answers in well under this. (No socket, or a refused
// one, is decided by the raw connect alone -- gRPC would retry a dead target
// until this deadline.)
inline constexpr std::chrono::milliseconds kServerProbeTimeout = std::chrono::seconds(2);
// A spawned server must become reachable within this -- one budget for
// waiting on another client's spawn and for our own: a cold start (plugins,
// database, provider discovery kicked off) takes seconds; this reports a
// server that will never come up without leaving the user staring for long.
inline constexpr std::chrono::milliseconds kServerStartupTimeout = std::chrono::seconds(25);
// The raw-connect cadence while waiting for a spawned server (or another
// client's spawn lock): a connect to a unix socket costs microseconds, so
// this only bounds how late a server that just bound is noticed.
inline constexpr std::chrono::milliseconds kServerSpawnPollInterval{50};
// The spawned server closes every descriptor above its status pipe up to
// this (or the soft open-file limit, if lower) before exec: whatever a client
// thread opened meanwhile must not live on in the server. Above any client's
// real descriptor count, and a bounded number of close() calls post-fork.
inline constexpr int kSpawnInheritedFdCeiling = 4096;
// The channel's connect wait once a server is known reachable.
inline constexpr std::chrono::seconds kChannelConnectTimeout{5};
// Servers found draining, one after another, before a connect gives up: each
// handover waits for the exiting server to be gone, so a second one is
// already a server that exited the moment it started; a third is a loop.
inline constexpr int kMaxServerHandovers = 2;

// --- reconnecting a tab ----------------------------------------------------------

// Attempts a tab whose stream died on the transport makes before it gives up
// and says so (a message then starts over): with the delays below, about 15 s
// plus the attempts' own time -- a server restart (or a respawn, which has its
// own kServerStartupTimeout inside one attempt) fits, a server that keeps dying
// is not retried for ever.
inline constexpr int kReconnectMaxAttempts = 6;
// The first attempt runs at once; each later one waits twice the last wait,
// from this, up to the cap: a blip is bridged at once, a server still coming
// up is not hammered.
inline constexpr std::chrono::milliseconds kReconnectInitialDelay{500};
inline constexpr std::chrono::milliseconds kReconnectMaxDelay = std::chrono::seconds(8);
// How long a reconnect gives the server hold to end with the connection it
// rode before taking it for live (SessionClient::Reconnect): a connection that
// went fails its calls together, so this is ample; it is spent in full only
// when just a stream failed and the hold stands.
inline constexpr std::chrono::milliseconds kReconnectHoldEndWait = std::chrono::seconds(2);

}  // namespace minimal::client
