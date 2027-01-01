#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/mcp/mcp_tool.hpp"
#include "policy.hpp"

namespace minimal::mcp {

enum class McpTransport { Stdio, Http };

// `argv` is the stdio command and its arguments, passed to the child as-is
// (argv[0] resolved against the child's PATH). The child inherits the
// server's environment with `env` layered over it. `env`/`headers` arrive
// pre-interpolated: the manager resolves ${ENV_VAR} at connect time and never
// logs the values.
struct McpEndpoint {
    McpTransport transport = McpTransport::Stdio;
    std::vector<std::string> argv;
    std::string url;
    std::unordered_map<std::string, std::string> env;
    std::unordered_map<std::string, std::string> headers;
};

struct McpLimits {
    std::chrono::milliseconds connect = kDefaultConnectTimeout;
    std::chrono::milliseconds request = kDefaultRequestTimeout;
    // tools/list pagination cap (http transport). 0 is never legal: the
    // settings loader rejects it.
    std::int64_t max_list_pages = kDefaultMaxListPages;
    // McpClientManager-only (not read by McpConnection/the transports below):
    // the floor between restart ATTEMPTS for one server after a failure.
    // Carried here rather than as its own constructor parameter because
    // McpLimits is already the one settings-derived bundle the manager holds.
    std::chrono::milliseconds restart_cooldown = kDefaultRestartCooldown;
};

// The server-originated-notification seam (signal channels). The sink
// receives the raw JSON-RPC notification line from the connection's read
// thread and MUST NOT BLOCK -- a slow sink stalls response matching for every
// in-flight request on the connection. Empty means no sink: notifications are
// dropped silently.
using NotificationSink = std::function<void(const std::string&)>;

// One live MCP server connection -- a spawned stdio subprocess (newline-
// delimited JSON-RPC over its stdin/stdout, launched through sidecar::Launch)
// or a Streamable-HTTP endpoint (over net::HttpClient + SseParser). Both share
// one JSON-RPC layer; only the round trip differs.
//
// ALL protocol I/O runs on one dedicated thread: a caller-visible timeout or a
// CancelTurn is honoured by keeping the blocking call off the caller's
// thread, and one thread serialises calls to the shared server. Callers wait
// on their cancellation token's condition variable (tools::CancelToken):
// completion and cancellation both notify it, so a waiter wakes on exactly
// the events that can change its outcome -- no polling. A request already
// sent may still complete in the background after its caller gave up
// (accepted asymmetry -- the same class as bash's killpg window); one still
// queued when its caller gives up is never sent. Teardown asks the stdio child
// to exit, which fails its in-flight request at once; a worker that still does
// not leave in time is detached, holding its state by shared_ptr, so
// destruction cannot hang on a dead server.
class McpConnection : public McpInvoker {
public:
    struct ToolListing {
        std::string name;        // bare name, as the server knows it
        std::string description;
        nlohmann::json input_schema;
    };

    struct Failure {
        std::string message;
    };

    // The per-endpoint I/O implementation, behind the worker thread. Declared
    // here so the anonymous-namespace transports below can inherit it; defined
    // entirely in the .cpp.
    struct Transport;

    // Spawns/connects and completes the MCP initialize handshake. nullptr with
    // `error` set on failure. The handshake is bounded by limits.connect; a
    // failed one's teardown can add up to kWorkerJoinGrace and, for a stdio
    // child that ignores SIGTERM, kChildTerminateGrace. `sink`
    // (stdio only) receives server-originated notifications on the reader
    // thread, from the handshake on; it must not block.
    static std::unique_ptr<McpConnection> Open(const McpEndpoint& endpoint,
                                               const McpLimits& limits,
                                               const std::string& client_name,
                                               const std::string& client_version,
                                               Failure& error,
                                               const NotificationSink& sink = nullptr);

    // Waits for every thread a connection started -- its worker, a stdio
    // child's escalation -- to finish, the ones a teardown detached included
    // (a worker wedged past kWorkerJoinGrace). They run plugin code and log,
    // so the plugin's shutdown waits for them, once every connection is torn
    // down, before the exit destroys what they touch. False when one is still
    // running at `bound`.
    static bool WaitForThreads(std::chrono::milliseconds bound);

    ~McpConnection() override;
    McpConnection(const McpConnection&) = delete;
    McpConnection& operator=(const McpConnection&) = delete;

    // The initialize result, as far as a channel cares: the server's
    // `capabilities` object (serialized JSON; the manager greps it for the
    // minimal/signal capability) and its `instructions` string. Read AFTER
    // Open() returns -- initialize wrote them on the worker and the Open
    // slot-wait gives the happens-before, so the reads need no lock. Not
    // transport I/O: plain member reads, never a round trip.
    std::string ServerCapabilitiesJson() const;
    std::string Instructions() const;

    // Liveness probe for session start and /agent switches. Value, not
    // exception: a dead server is an expected state, not a crash.
    bool Ping(const tools::CancelTokenPtr& cancel, Failure& error);

    // Ping, but only on an idle worker: nullopt, and nothing sent, while a
    // request runs or waits. A ping would queue behind them, so a busy
    // connection is judged by those requests instead: each is bounded by the
    // request timeout, and one that times out marks the connection dead.
    std::optional<bool> PingIfIdle(Failure& error);

    // tools/list. nullopt with `error` set on failure.
    std::optional<std::vector<ToolListing>> ListTools(const tools::CancelTokenPtr& cancel,
                                                      Failure& error);

    // McpInvoker -- the path McpTool::execute takes. Always returns a value;
    // timeouts, dead servers, protocol errors and cancellation all become
    // outcome.error. Never throws, never outlives its deadline by design (the
    // background request itself may). A null token means no cancellation
    // path: deadline-only, which is also what tests that never cancel want.
    McpCallOutcome CallTool(std::string_view tool_name, const nlohmann::json& arguments,
                            const tools::CancelTokenPtr& cancel) override;

private:
    struct WorkerState;

    McpConnection(std::shared_ptr<WorkerState> worker, std::shared_ptr<Transport> transport,
                  std::thread loop);
    // Idempotent: stops the worker (queued jobs complete unrun), aborts the
    // transport, and joins the worker if it leaves within kWorkerJoinGrace. A
    // worker still wedged in a blocking call past that is detached -- it holds
    // its state by shared_ptr and exits when the abort ends the call; it
    // stays counted for WaitForThreads.
    void Teardown();

    std::shared_ptr<WorkerState> worker_;
    std::shared_ptr<Transport> transport_;  // shared: every queued job captures a copy
    std::thread loop_;
    std::chrono::milliseconds request_timeout_ = kDefaultRequestTimeout;
};

}  // namespace minimal::mcp
