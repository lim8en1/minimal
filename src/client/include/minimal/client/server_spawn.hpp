#pragma once

// Client-side auto-spawn: connect-or-start for the local server.
//
// The default topology is one server per user, started implicitly by the first
// client that needs it and gone by its own idle exit once no client holds it
// (SessionClient::HoldServer), no session is live and no task is pending. This module owns the first half: when
// nothing is listening on a unix-socket target, spawn `minimal-server` detached
// and wait for the socket to come up.
//
// Deliberately narrow:
//   * Unix-socket targets ONLY. An explicit --server to a remote address is
//     outside the local-only trust model (ARCHITECTURE.md, Distribution); it
//     is the user's job to start that server.
//   * The spawned server is a peer of one started by hand, not a child the
//     client manages: double-fork + setsid detaches it fully, and its lifetime
//     is governed by the same reaper settings as any other server.
//   * The double fork means the spawner cannot wait() for the server, so its
//     exit is seen through a liveness pipe instead: the server holds the
//     write end (--spawn-status-fd) and never writes, so EOF is its exit. A
//     server that dies during startup is reported at once with the FATAL
//     lines it logged; one that neither exits nor binds is reported when the
//     startup budget runs out. Either way the message names the spawn log.
//   * Readiness is a raw connect() to the socket file, then one gRPC
//     handshake: gRPC alone cannot tell a missing socket from a slow one and
//     retries until its deadline, which every cold start used to wait out.

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <grpcpp/support/status.h>

#include "minimal/client/connection_policy.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/v1/fwd.hpp"

namespace minimal::client {

struct SpawnOptions {
    bool enabled = true;  // --no-autospawn clears this
    std::chrono::milliseconds startup_timeout = kServerStartupTimeout;
};

// True when `target` names a filesystem socket this module could spawn a server
// for (the unix:// scheme -- exactly what the server's --listen accepts).
bool IsSpawnableTarget(const std::string& target);

// Where EnsureServerRunning would exec. Order: $MINIMAL_SERVER_BIN, then the
// client's own directory (installed layout), then the build-tree layout.
// Empty when nothing usable was found.
std::string LocateServerBinary();

// Ensures something is listening on `target`. Spawns a detached server when
// enabled, the target is spawnable, and no server binary was overridden away.
// `progress` receives human-readable status lines (stderr material); it may be
// empty. Returns whether the target is reachable on return. `spawned`, when
// given, is set to whether a server was started (a failure after a spawn has
// already been explained through `progress`).
//
// Concurrent clients spawn ONE server: the spawn is serialized on
// `<socket>.spawn.lock` (common/server_handover.hpp), and a client that
// waited for it re-probes before spawning. Unserialized, two runs that both found no server each started
// one, and the loser died on plugins.db's lock while its client reported a
// failed start beside a server that was coming up. The wait for that lock and
// for our own spawn share one budget, `options.startup_timeout`.
//
// A socket file that refuses connections is a dead server's leftover: it is
// spawned over at once (the new server replaces the file).
//
// `liveness`, when given, receives the read end of a spawned server's
// liveness pipe (-1 when none was spawned, or the one spawned did not come
// up) for the caller to close once it
// holds the server or gives up; otherwise it is closed here. The server reads
// it closed before any call as its spawner gone, and stops waiting for its
// first client (common/server_handover.hpp).
bool EnsureServerRunning(const std::string& target, const SpawnOptions& options,
                         const std::function<void(const std::string&)>& progress = {},
                         bool* spawned = nullptr, int* liveness = nullptr);

// Whether `status` is a draining server's refusal (common::kServerDrainingDetail
// in its details): that server is on its way out, and the next one is the one
// to reach.
bool IsServerDraining(const grpc::Status& status);

// A client connected to `target` and holding its server for the client's
// lifetime (SessionClient::HoldServer).
struct HeldConnection {
    // The channel of the last attempt; null when the handover timed out.
    std::shared_ptr<SessionClient> client;
    bool reachable = false;  // EnsureServerRunning said so
    bool connected = false;  // ... and the channel connected
    bool spawned = false;    // this client started the server it reached
    // HoldServer's answer (UNAVAILABLE unconnected); DEADLINE_EXCEEDED,
    // saying why, when the handover timed out.
    grpc::Status hold;
    // A server on its way out did not finish leaving within the budget, or
    // left too late to reach the next one (and `progress` said so): no
    // server was reached, and `hold` says why.
    bool handover_timed_out = false;
};

// Every entry point's connect: EnsureServerRunning, the channel, the hold. A
// server that turns the hold away as draining (IsServerDraining), or is gone
// between the probe and the hold, has committed to exiting and holds the
// spawn lock until it is gone, so this waits for the lock and then reaches,
// or starts, the next server the same way EnsureServerRunning handles a dead
// socket: a client arriving mid-exit gets a server, not a failure. An exiting
// server that could not take the lock is waited out the same way: until its
// listener closes (the socket file as it was before the channel was made --
// a replacement is never mistaken for it). Reaching a server -- the waits for one to come up or to
// go -- fits in one options.startup_timeout, at most kMaxServerHandovers
// times; past that the last answer is returned. The channel connect and the
// hold of a server reached have their own bounds (kChannelConnectTimeout,
// kPresenceConfirmDeadline), so a server found late is not failed for the
// budget it took to find. A server spawned with too little of the budget
// left to be reached is not left behind for long: "awaiting first client"
// bounds a server its spawner never reaches.
HeldConnection ConnectAndHold(const std::string& target, const SpawnOptions& options,
                              const std::function<void(const std::string&)>& progress = {});

// A reconnect's way back to a server (AppState::SetServerRecovery): the one
// at `target`, or -- nothing running there -- one started as at startup
// (EnsureServerRunning with `options`; concurrent callers start one), then
// `client`'s channel and hold on it (SessionClient::Reconnect). UNAVAILABLE,
// saying why, when none was reached. `progress` as EnsureServerRunning's.
grpc::Status ReconnectServer(SessionClient& client, const std::string& target,
                             const SpawnOptions& options,
                             const std::function<void(const std::string&)>& progress = {});

// Whether the server that answered GetServerInfo with (status, info) is the
// same build as this client. Compares abi_tag (toolchain + git revision), not
// the release version: the stale server that matters is the one left running
// across a rebuild at the same release.
//   kSame       -- connect.
//   kOther      -- refuse (unless --allow-version-mismatch): a different tag,
//                  or UNIMPLEMENTED (a server older than the RPC). `message`
//                  names both builds and a way out that fits the case: the
//                  binary to rebuild when this client spawned it (`spawned`;
//                  rerunning would only spawn it again), `kill <pid>` for a
//                  local socket, nothing local for a remote target.
//   kUnverified -- any other failure (a timeout, an auth refusal): not a
//                  version problem, so never refused as one -- `message` is a
//                  warning, and the connection proceeds; the first real call
//                  reports its own error.
struct ServerBuildCheck {
    enum class Verdict { kSame, kOther, kUnverified };
    Verdict verdict = Verdict::kSame;
    std::string message;
};
ServerBuildCheck CheckServerBuild(const grpc::Status& status, const v1::ServerInfo& info,
                                  const std::string& target, bool spawned);

// The log a spawned server's stdout/stderr lands in.
std::string SpawnedServerLogPath();

}  // namespace minimal::client
