#include "client_entry.hpp"

#include <signal.h>

#include <chrono>
#include <cstdio>
#include <limits>

#include "minimal/client/server_spawn.hpp"
#include "minimal/client/connection_policy.hpp"
#include "minimal/common/config_paths.hpp"

namespace minimal::client::app {

SessionClient::CreateOptions DefaultCreateOptions() {
    SessionClient::CreateOptions opts;
    opts.project_root = CurrentProjectRootOrEmpty();
    return opts;
}

std::shared_ptr<SessionClient> ConnectOrReport(const std::string& target, bool autospawn,
                                               bool allow_version_mismatch) {
    SpawnOptions spawn_options;
    spawn_options.enabled = autospawn;
    auto connection = ConnectAndHold(target, spawn_options, [](const std::string& line) {
        std::fprintf(stderr, "minimal: %s\n", line.c_str());
    });
    const bool reachable = connection.reachable;
    const bool spawned = connection.spawned;
    auto client = std::move(connection.client);
    if (connection.connected) {
        // From here the server stays for as long as this client runs. A
        // build without the hold (UNIMPLEMENTED) is the build check's to
        // report below.
        if (const auto& held = connection.hold;
            !held.ok() && held.error_code() != grpc::StatusCode::UNIMPLEMENTED) {
            std::fprintf(stderr, "minimal: the server at %s did not take this client: %s\n",
                         target.c_str(), held.error_message().c_str());
            return nullptr;
        }
        const auto info = client->GetServerInfo();
        const auto check = CheckServerBuild(info.status, info.info, target, spawned);
        using Verdict = ServerBuildCheck::Verdict;
        if (check.verdict == Verdict::kSame) return client;
        std::fprintf(stderr, "minimal: %s\n", check.message.c_str());
        if (check.verdict == Verdict::kUnverified) return client;
        if (allow_version_mismatch) {
            std::fprintf(stderr, "minimal: continuing anyway (--allow-version-mismatch)\n");
            // A server older than the hold keeps itself up only for an open
            // session: before one is opened, its idle exit may run under this
            // client.
            if (connection.hold.error_code() == grpc::StatusCode::UNIMPLEMENTED) {
                std::fprintf(stderr,
                             "minimal: that server cannot be held open; it may exit while no "
                             "session is open\n");
            }
            return client;
        }
        // The server this client just started is of no use to anyone: left
        // running it would only answer the next run the same way.
        if (spawned && info.status.ok() && info.info.pid() > 0 &&
            info.info.pid() <= std::numeric_limits<pid_t>::max()) {
            ::kill(static_cast<pid_t>(info.info.pid()), SIGTERM);
        }
        std::fprintf(stderr, "(or pass --allow-version-mismatch to connect regardless)\n");
        return nullptr;
    }
    // A spawned server that failed has already said why (its fatal lines, or
    // the log to read); "start one yourself" would only bury that. So has a
    // server that did not finish shutting down: one is running there.
    if ((spawned && !reachable) || connection.handover_timed_out) return nullptr;
    // Up, by the spawn's own probe, yet this client's channel never
    // connected: it is THIS client's server, so its log is the lead, not
    // "start one yourself".
    if (spawned) {
        std::fprintf(stderr, "minimal: the server this client started at %s is not answering; see %s\n",
                     target.c_str(), SpawnedServerLogPath().c_str());
        return nullptr;
    }
    std::fprintf(stderr, "minimal: cannot reach a minimal-server at %s\n", target.c_str());
    // minimal-server listens on a socket path only: for any other target
    // there is no command line to offer.
    if (target.starts_with(common::kUnixSocketScheme)) {
        std::fprintf(stderr, "minimal: start one with: minimal-server --listen %s\n",
                     target.c_str() + common::kUnixSocketScheme.size());
    }
    return nullptr;
}

}  // namespace minimal::client::app
