#pragma once

// Who a launched process belongs to, told to the process itself. Every child
// the server starts -- bash and python tool calls, commands-md sources, hook
// actions, MCP stdio servers -- goes through sidecar::Launch, which sets
//   MINIMAL_SERVER      the server's own socket path (its identity),
//   MINIMAL_SESSION_ID  the session the process was started for,
//   MINIMAL_GROUP_ID    that session's run group, when it has one,
// and removes any inherited copy otherwise, so a stale value from the
// server's own environment never reaches a child. A `minimal` started by
// such a process links its session to the launching one (launched_by) and
// joins its group, without any plugin exporting anything.
//
// The session is the CALLING THREAD's: core sets a ScopedLaunchContext where
// work runs on a session's behalf (its worker, its tool pool, an off-worker
// command, a queued hook), so a plugin's Launch needs no session argument.
// A process started outside any session (a sessionless command) gets
// MINIMAL_SERVER only -- and so does one launched with LaunchSpec::shared (an
// MCP stdio server, shared by every session), on whatever thread.
//
// Core only: plugins never set or read this; they just call Launch.

#include <map>
#include <string>

namespace minimal::sidecar {

inline constexpr const char* kEnvServer = "MINIMAL_SERVER";
inline constexpr const char* kEnvSessionId = "MINIMAL_SESSION_ID";
inline constexpr const char* kEnvGroupId = "MINIMAL_GROUP_ID";

struct LaunchContext {
    std::string session_id;
    std::string group_id;
};

// Once at startup, before any session exists: the socket path clients reach
// this server at. Empty (tests, a TCP listener) leaves MINIMAL_SERVER unset.
void SetServerIdentity(std::string socket_path);

// The calling thread's context; empty outside any session.
LaunchContext CurrentLaunchContext();

// Sets the calling thread's context for its lifetime, restoring the previous
// one after (scopes nest: a subagent's worker is its own thread, but a hook
// queued from inside a session runs on a shared one).
class ScopedLaunchContext {
public:
    explicit ScopedLaunchContext(LaunchContext context);
    ~ScopedLaunchContext();
    ScopedLaunchContext(const ScopedLaunchContext&) = delete;
    ScopedLaunchContext& operator=(const ScopedLaunchContext&) = delete;

private:
    LaunchContext previous_;
};

// What Launch does to every child environment: the three variables set from
// the identity and the calling thread's context, or removed. `shared`: the
// session and group are removed whatever the context.
void ApplyLaunchContext(std::map<std::string, std::string>& env, bool shared = false);

}  // namespace minimal::sidecar
