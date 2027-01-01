#include "minimal/rpc/server.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <system_error>
#include <utility>

#include <grpcpp/server_builder.h>

#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::rpc {
namespace {

using FileId = SocketFileIdentity;

std::optional<FileId> SocketIdAt(const std::filesystem::path& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return std::nullopt;
#if defined(__APPLE__)
    const struct timespec& changed = st.st_ctimespec;
#else
    const struct timespec& changed = st.st_ctim;
#endif
    return FileId{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino),
                  static_cast<std::int64_t>(changed.tv_sec),
                  static_cast<std::int64_t>(changed.tv_nsec)};
}

// Unlinks `path` only while it still names the socket `id`. POSIX has no
// compare-and-unlink, so a replacement bound between the lstat and the unlink
// can still be removed -- a window of two syscalls, where it used to be every
// moment between a check and a remove done seconds apart (or no check at all).
void RemoveIfStill(const std::filesystem::path& path, const FileId& id) {
    if (SocketIdAt(path) == id) ::unlink(path.c_str());
}

// A socket file left behind by a crashed server would block every future bind.
// Removing one is safe only when it IS a socket and nothing is listening on it,
// which connect() answers definitively -- an existence check cannot, and would
// happily delete a live server's socket out from under it. Anything else at
// the path (nothing, a regular file someone left there) is not ours to delete:
// the bind then fails and listening() reports it. Returns the dead socket's
// identity, so the removal can make sure it is still that file: a second
// server starting on the same stale socket may have replaced it meanwhile.
std::optional<FileId> DeadSocketAt(const std::filesystem::path& path) {
    const std::string name = path.string();
    if (name.size() + 1 > sizeof(sockaddr_un{}.sun_path)) return std::nullopt;
    const auto id = SocketIdAt(path);
    if (!id) return std::nullopt;

    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return std::nullopt;
    // Non-blocking: a live but wedged server whose accept queue is full
    // would park a blocking connect -- and startup with it. A unix connect
    // never goes in progress: it answers at once, EAGAIN for that full queue
    // (alive, so kept).
    if (const int flags = ::fcntl(fd, F_GETFL);
        flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(fd);
        return std::nullopt;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof(address.sun_path), "%s", name.c_str());

    const bool connected =
        ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    const int connect_errno = errno;
    ::close(fd);

    // Listening: alive. ENOENT: the file the lstat saw is already gone --
    // nothing to remove, and whatever replaced it is not known to be dead.
    if (connected) return std::nullopt;
    return connect_errno == ECONNREFUSED ? id : std::nullopt;
}

// Why the bind most likely failed: gRPC only reports that it did. Checked in
// the order an operator would want to hear it.
std::string DiagnoseBindFailure(const std::filesystem::path& path) {
    if (path.string().size() + 1 > sizeof(sockaddr_un{}.sun_path)) {
        return "the path is too long for a unix socket";
    }
    struct stat st {};
    if (::lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) return "something that is not a socket is in the way";
        return "a server is already listening there";
    }
    if (::access(path.parent_path().c_str(), W_OK | X_OK) != 0) {
        return "cannot create it in " + path.parent_path().string() + ": " +
               std::strerror(errno);
    }
    return "the bind failed (see the log)";
}

// Owner-only file creation for the guard's lifetime. umask is process-wide,
// so a file another thread creates meanwhile is owner-only too -- tighter,
// never looser.
class OwnerOnlyUmask {
public:
    OwnerOnlyUmask() : previous_(::umask(S_IRWXG | S_IRWXO)) {}
    ~OwnerOnlyUmask() { ::umask(previous_); }
    OwnerOnlyUmask(const OwnerOnlyUmask&) = delete;
    OwnerOnlyUmask& operator=(const OwnerOnlyUmask&) = delete;

private:
    mode_t previous_;
};

}  // namespace

std::string SocketTarget(const std::filesystem::path& socket_path) {
    return std::string(common::kUnixSocketScheme) + socket_path.string();
}

Server::Server(SessionServiceImpl& service, std::filesystem::path socket_path,
               std::chrono::milliseconds shutdown_grace)
    : gate_(service.gate()), socket_path_(std::move(socket_path)), shutdown_grace_(shutdown_grace) {
    // The socket IS the access control boundary (the topology is local and
    // single-user -- see server.hpp). Created owner-only from the start: a
    // chmod after the bind left a window in which, under a permissive umask,
    // another local user could connect. The directories made for it here are
    // owner-only too; an existing one is the operator's and left as it is.
    const OwnerOnlyUmask owner_only;
    std::error_code ec;
    std::filesystem::create_directories(socket_path_.parent_path(), ec);

    if (const auto dead = DeadSocketAt(socket_path_)) RemoveIfStill(socket_path_, *dead);

    grpc::ServerBuilder builder;
    // EXPLICIT message limits (common::kMaxWireMessageBytes, the client's
    // too). The gRPC defaults were asymmetric and implicit: receive capped at
    // 4 MB (a large tool_use input or a fat rewind payload failed with an
    // opaque RESOURCE_EXHAUSTED), send unlimited.
    builder.SetMaxReceiveMessageSize(static_cast<int>(common::kMaxWireMessageBytes));
    builder.SetMaxSendMessageSize(static_cast<int>(common::kMaxWireMessageBytes));
    // Accept the client's keepalive (common/policy.hpp). The gRPC default
    // allows one data-less ping per five minutes and GOAWAYs the connection
    // after two early ones: a client pinging an idle session stream would
    // lose every stream on it within a minute. Pings are permitted without an
    // open call too, so one racing the last call's end is not a strike: on a
    // SERVER this argument is read on receipt too (chttp2 frame_ping.cc), and
    // without it a ping on a connection with no open stream is held to one per
    // two hours, whatever the interval above says.
    builder.AddChannelArgument(GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS,
                               static_cast<int>(common::kWireMinPingInterval.count()));
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 1);
    int selected_port = 0;
    builder.AddListeningPort(SocketTarget(socket_path_), grpc::InsecureServerCredentials(),
                             &selected_port);
    builder.RegisterService(&service);
    server_ = builder.BuildAndStart();  // null when the socket could not be bound
    if (server_ == nullptr) listen_problem_ = DiagnoseBindFailure(socket_path_);
    if (server_ != nullptr) {
        // Belt and braces over the umask: a platform whose bind ignores it
        // still ends owner-only. Best-effort: a failure is logged, not fatal,
        // rather than refusing to serve over a socket that exists. Only when
        // needed: a chmod moves the file's change time, which a client may
        // already have taken as this server's identity (SocketFileId).
        struct stat st {};
        const bool owner_only = ::lstat(socket_path_.c_str(), &st) == 0 &&
                                (st.st_mode & (S_IRWXU | S_IRWXG | S_IRWXO)) == S_IRWXU;
        if (!owner_only && ::chmod(socket_path_.c_str(), S_IRWXU) != 0) {
            common::DefaultLogger().warn("could not restrict permissions on {}: {}",
                                         socket_path_.string(), std::strerror(errno));
        }
        socket_id_ = SocketIdAt(socket_path_);
    }
}

Server::~Server() {
    Shutdown();
    // The socket file is ours only if we bound it, and only while it is still
    // the one we bound: teardown takes seconds after the listener stops, and a
    // client finding nothing to talk to may spawn a replacement that binds the
    // same path meanwhile -- removing THAT would strand every later client.
    // Leaving our own behind would make the next start pay for a stale-socket
    // probe that this can just avoid.
    // (RemoveIfStill's comment says what of the race is left.)
    if (server_ != nullptr && socket_id_) RemoveIfStill(socket_path_, *socket_id_);
}

void Server::Wait() {
    if (server_ == nullptr) return;

    // How long in-flight RPCs get to finish once shutdown is requested, before
    // they are cancelled. grpc::Server::Shutdown(deadline) does exactly that:
    // graceful until the deadline, forced cancellation at it.
    const auto grace = shutdown_grace_;

    // The blocking Shutdown() runs here, on a thread that is not serving an RPC,
    // so a handler can ask for shutdown without waiting on its own completion.
    std::thread shutdown_watcher([this, grace] {
        std::unique_lock<std::mutex> lock(mutex_);
        shutdown_cv_.wait(lock, [this] { return shutdown_requested_; });
        // THE DEADLINE. An unbounded graceful shutdown let a half-open stream --
        // a client whose process died without closing its socket -- block
        // Wait() and therefore process exit indefinitely: the stream errors
        // only when something is left to error it. In-flight work gets the
        // grace window; past it, the RPCs (and their sessions) are cancelled
        // and the process exits.
        const auto deadline = std::chrono::system_clock::now() + grace;
        // Released while Shutdown blocks, for the same reason the blocking
        // work lives on this thread at all: RequestShutdown() takes this
        // mutex, and a concurrent caller of it must not wait out the drain.
        lock.unlock();
        // Returns once every RPC has finished: early when they all drained,
        // at the deadline when grpc had to cancel the rest. That is the only
        // signal -- Wait() below returns right after this, either way. Timed
        // on the steady clock: a wall-clock step must not fake or hide it.
        const auto started = std::chrono::steady_clock::now();
        server_->Shutdown(deadline);
        if (std::chrono::steady_clock::now() - started >= grace) {
            common::DefaultLogger().warn(
                "shutdown grace ({} ms) expired with RPCs still in flight; they were cancelled",
                grace.count());
        }
    });

    server_->Wait();
    RequestShutdown();  // in case Wait() returned for some other reason
    shutdown_watcher.join();
    // The listener is closed: the socket file goes now, not after the
    // teardown that follows -- a client finding nothing there starts (or
    // waits on the spawn lock for) the next server instead of probing this
    // one. Only while it is still the file this server bound -- and only
    // here: past this, the inode freed may be a replacement's, which
    // ~Server's own check could not tell from ours.
    if (socket_id_) RemoveIfStill(socket_path_, *socket_id_);
    socket_id_.reset();
}

void Server::RequestShutdown() {
    // Before the flag: a call arriving while the listener closes is refused
    // as draining, so its client reaches the next server instead of failing.
    gate_.Close();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_requested_ = true;
    }
    shutdown_cv_.notify_all();
}

void Server::Shutdown() {
    RequestShutdown();
    if (server_ != nullptr) {
        // Deadline-bounded even here. The deadline-free overload waits for
        // EVERY in-flight RPC to drain, and this runs from ~Server(): a
        // flow-control-blocked Write to a deaf client -- the same wedge the
        // Wait() path guards against with a grace deadline -- would hang the
        // destructor (and therefore process exit) indefinitely. In-flight
        // work gets the same grace it gets on the Wait() path; past it, the
        // cancellation fires.
        server_->Shutdown(std::chrono::system_clock::now() + shutdown_grace_);
    }
}

}  // namespace minimal::rpc
