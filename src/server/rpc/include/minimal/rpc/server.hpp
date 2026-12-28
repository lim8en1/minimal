#pragma once

// Builds and runs the gRPC server on a unix socket.
//
// A unix socket, not a TCP port: the topology is local and single-user, so
// filesystem permissions are the access control and there is no port to collide
// with or accidentally expose. See ARCHITECTURE.md.
//
// NO DAEMON. The server shuts down once no client, session or pending task
// needs it (ServerHousekeeping): a client that spawns a server relies on it
// going away again.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include <grpcpp/grpcpp.h>

#include "minimal/rpc/session_service.hpp"
#include "minimal/rpc/policy.hpp"

namespace minimal::rpc {

// A socket path as a gRPC target (common::kUnixSocketScheme + path); the
// default path is common::DefaultSocketPath().
std::string SocketTarget(const std::filesystem::path& socket_path);

// Which socket file a path names: device, inode and status-change time.
// The time tells a replacement apart from the file it replaced when the
// filesystem hands it the freed inode -- the server never touches its socket
// file once it has taken this identity.
struct SocketFileIdentity {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::int64_t changed_s = 0;
    std::int64_t changed_ns = 0;
    bool operator==(const SocketFileIdentity&) const = default;
};

class Server {
public:
    // `socket_path` is a filesystem path, not a gRPC target string; the "unix://"
    // prefix is this class's business. `shutdown_grace` is how long in-flight
    // RPCs get to finish once shutdown is requested before they are cancelled
    // (kShutdownGrace in production; a test passes something short so a
    // half-open stream cannot wedge its process exit).
    explicit Server(SessionServiceImpl& service, std::filesystem::path socket_path,
                    std::chrono::milliseconds shutdown_grace = kShutdownGrace);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Null if the socket could not be bound. Reported rather than thrown so the
    // caller can print a usable diagnostic: listen_problem() says what is in
    // the way (a running server, a non-socket file, an unwritable directory).
    bool listening() const { return server_ != nullptr; }
    const std::string& listen_problem() const { return listen_problem_; }

    const std::filesystem::path& socket_path() const { return socket_path_; }
    std::string target() const { return SocketTarget(socket_path_); }

    // Blocks until shutdown is requested and the server has drained; the
    // socket file is removed (while it is still this server's) on the way out.
    void Wait();

    // ASYNCHRONOUS, and that is the point. grpc::Server::Shutdown() blocks until
    // every in-flight RPC completes, so calling it FROM an RPC handler deadlocks:
    // the handler waits for itself -- so a caller that may be on a handler
    // thread must be able to ask for shutdown without performing it. This only
    // closes the service's gate (every later call is refused as draining) and
    // sets a flag; a separate thread inside Wait() does the blocking part.
    void RequestShutdown();

    // Synchronous. Safe only from a thread that is not serving an RPC.
    void Shutdown();

private:
    CallGate& gate_;  // the service's: closed by RequestShutdown
    std::filesystem::path socket_path_;
    // The bound socket file's identity: ~Server removes the path only while
    // it still names this file, never a replacement server's -- one reusing
    // the freed inode has its own change time. Cleared once Wait() removed
    // it.
    std::optional<SocketFileIdentity> socket_id_;
    std::string listen_problem_;  // set when the bind failed
    std::unique_ptr<grpc::Server> server_;
    std::chrono::milliseconds shutdown_grace_;
    std::mutex mutex_;
    std::condition_variable shutdown_cv_;
    bool shutdown_requested_ = false;
};

}  // namespace minimal::rpc
