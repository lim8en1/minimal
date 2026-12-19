#include "minimal/client/server_spawn.hpp"

#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>

#include <grpcpp/create_channel.h>

#include "minimal/common/abi_tag.hpp"
#include "minimal/common/bundled_assets.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/env.hpp"
#include "minimal/common/fd_hygiene.hpp"
#include "minimal/client/policy.hpp"

namespace minimal::client {
namespace {

// The server socket path a unix:// target names -- the same string --listen
// takes (rpc::SocketTarget is this function's inverse).
std::optional<std::filesystem::path> SocketPathOf(const std::string& target) {
    if (!target.starts_with(common::kUnixSocketScheme)) return std::nullopt;
    const std::string path = target.substr(common::kUnixSocketScheme.size());
    if (path.empty()) return std::nullopt;
    std::filesystem::path socket(path);
    // The spawned child chdir's to "/" before exec: a RELATIVE socket path
    // would bind under / while the client probes the same string resolved
    // against its own cwd -- the two could never meet. Anchor relative paths
    // to the client's cwd here, once, so spawn and probe agree.
    if (socket.is_relative()) socket = std::filesystem::absolute(socket);
    return socket;
}

bool ExecutableFile(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return false;
    const auto perms = std::filesystem::status(path, ec).permissions();
    if (ec) return false;
    return (perms & std::filesystem::perms::owner_exec) != std::filesystem::perms::none;
}

// The fd number the server's liveness pipe end is placed at in the child
// (passed as --spawn-status-fd). Any fd above stderr works; a fixed one keeps
// the post-fork code allocation-free.
constexpr int kStatusFd = STDERR_FILENO + 1;
// The exec below names it as a literal (post-fork, nothing may allocate a
// formatted string): the two must not drift apart.
static_assert(kStatusFd == 3, "the exec'd --spawn-status-fd \"3\" names kStatusFd");

// Double fork: the intermediate child exits immediately (the client's waitpid
// below never blocks), the real server is orphaned into init's care and holds
// no controlling terminal. Its exit is observable only through the liveness
// pipe: the server holds the write end (fd kStatusFd, --spawn-status-fd) and
// never writes, so the returned read end hits EOF exactly when it exits.
// Returns the read end, or -1 when the spawn failed.
int SpawnDetached(const std::filesystem::path& binary, const std::filesystem::path& socket_path,
                  const std::string& log_path) {
    // Mark every inherited/long-lived descriptor close-on-exec BEFORE the
    // fork: the exec'd server would otherwise inherit whatever this client
    // holds (gRPC channel fds, log handles, plugin fds). Marking is harmless
    // for the client itself -- CLOEXEC only closes at exec, and this process
    // never execs -- while the grandchild's execl now inherits nothing but
    // the redirects it opens itself. The server main() runs its own sweep
    // after listen; this covers the one descriptor source it cannot see.
    (void)common::MarkInheritedFdsCloseOnExec();

    int status_pipe[2] = {-1, -1};
    if (::pipe(status_pipe) != 0) return -1;
    // Both ends CLOEXEC in the client (another thread's fork+exec must not
    // inherit them); the grandchild's dup2 below makes its copy inheritable.
    ::fcntl(status_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(status_pipe[1], F_SETFD, FD_CLOEXEC);

    common::PrepareForFork();   // the client's RPC/render threads may be running
    const pid_t middle = ::fork();
    if (middle < 0) {
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        return -1;
    }
    if (middle == 0) {
        ::signal(SIGHUP, SIG_IGN);
        // sh's statuses: 126 "could not run", 127 "could not execute".
        constexpr int kCouldNotRun = 126;      // NOLINT(readability-magic-numbers): sh
        constexpr int kCouldNotExecute = 127;  // NOLINT(readability-magic-numbers): sh
        if (::setsid() < 0) _exit(kCouldNotRun);
        const pid_t server = ::fork();
        if (server < 0) _exit(kCouldNotRun);
        if (server == 0) {
            const int log_fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (log_fd >= 0) {
                ::dup2(log_fd, STDOUT_FILENO);
                ::dup2(log_fd, STDERR_FILENO);
                if (log_fd > STDERR_FILENO) ::close(log_fd);
            }
            const int null_fd = ::open("/dev/null", O_RDONLY);
            if (null_fd >= 0) {
                ::dup2(null_fd, STDIN_FILENO);
                if (null_fd != STDIN_FILENO) ::close(null_fd);
            }
            [[maybe_unused]] const int chdir_rc = ::chdir("/");
            // The write end at a fixed fd, inheritable across exec (dup2
            // clears FD_CLOEXEC on the new descriptor).
            if (status_pipe[1] != kStatusFd) {
                ::dup2(status_pipe[1], kStatusFd);
                ::close(status_pipe[1]);
            } else {
                ::fcntl(kStatusFd, F_SETFD, 0);
            }
            ::execl(binary.c_str(), binary.filename().c_str(), "--listen",
                    socket_path.c_str(), "--spawn-status-fd", "3",
                    static_cast<char*>(nullptr));
            // execl failed. stderr IS the log (redirected above), so one
            // line here turns "a startup timeout of silence, empty log" into a diagnosis.
            // Plain write() + manual formatting only: post-fork in a
            // multithreaded process, malloc (std::string) can deadlock on a
            // lock another thread held at fork time.
            constexpr std::string_view kPrefix = "minimal-server: failed to exec (errno=";
            constexpr int kDecimal = 10;  // NOLINT(readability-magic-numbers): base ten
            constexpr std::size_t kMaxDigits = std::numeric_limits<int>::digits10 + 1;
            char buf[kPrefix.size() + kMaxDigits + sizeof(")\n")];
            std::size_t len = 0;
            for (const char c : kPrefix) buf[len++] = c;
            int err = errno;
            char digits[kMaxDigits];
            std::size_t dlen = 0;
            do {
                digits[dlen++] = static_cast<char>('0' + err % kDecimal);
                err /= kDecimal;
            } while (err > 0 && dlen < kMaxDigits);
            while (dlen > 0) buf[len++] = digits[--dlen];
            buf[len++] = ')';
            buf[len++] = '\n';
            [[maybe_unused]] const ssize_t write_rc = ::write(STDERR_FILENO, buf, len);
            _exit(kCouldNotExecute);
        }
        _exit(0);
    }
    ::close(status_pipe[1]);  // only the server holds the write end now
    int status = 0;
    while (::waitpid(middle, &status, 0) < 0 && errno == EINTR) {
    }
    return status_pipe[0];
}

// True once the server holding the pipe's write end has exited (EOF/HUP).
bool ServerExited(int status_fd) {
    pollfd entry{status_fd, POLLIN, 0};
    if (::poll(&entry, 1, 0) <= 0) return false;
    if (entry.revents & (POLLHUP | POLLERR)) return true;
    char byte = 0;
    return ::read(status_fd, &byte, 1) == 0;
}

// What the spawned server wrote to its log in THIS run (from `offset`), its
// FATAL lines first -- the reason it exited.
std::string NewLogTail(const std::string& log_path, std::uintmax_t offset) {
    std::ifstream in(log_path);
    if (!in) return {};
    in.seekg(static_cast<std::streamoff>(offset));
    std::string line, fatal, rest;
    while (std::getline(in, line)) {
        if (line.find("FATAL") != std::string::npos || line.find("startup aborted") != std::string::npos ||
            line.find("failed to exec") != std::string::npos) {
            fatal += line + "\n";
        } else if (line.find("[warning]") == std::string::npos &&
                   line.find("[info]") == std::string::npos) {
            rest += line + "\n";
        }
    }
    return fatal.empty() ? rest : fatal;
}

// The cross-client spawn lock (server_spawn.hpp, EnsureServerRunning). flock,
// not fcntl: an flock belongs to the open file description, so two clients in
// one process exclude each other too, and it dies with its holder -- a client
// killed mid-spawn never wedges the next. The file is never unlinked:
// removing a lock file races the next opener onto a different inode.
class SpawnLock {
public:
    explicit SpawnLock(const std::filesystem::path& socket_path)
        : fd_(::open((socket_path.string() + ".spawn.lock").c_str(),
                     O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR)) {}
    ~SpawnLock() {
        if (fd_ >= 0) ::close(fd_);
    }
    SpawnLock(const SpawnLock&) = delete;
    SpawnLock& operator=(const SpawnLock&) = delete;

    // A lock that cannot be taken at all (the file would not open, the
    // filesystem refuses flock) counts as held: it narrows a race, it must
    // never be the reason a server does not start.
    bool TryAcquire() {
        if (fd_ < 0 || ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return true;
        return errno != EWOULDBLOCK && errno != EINTR;
    }

    bool AcquireBy(std::chrono::steady_clock::time_point deadline) {
        while (!TryAcquire()) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(kServerStartupPoll);
        }
        return true;
    }

private:
    int fd_;
};

// A probe channel of our own: the caller's SessionClient may not exist yet, and
// its channel would connect lazily anyway. Reachable == listening, which is
// what "the server is up" means here (the bind happens after plugin load and
// the sanity check; anything earlier simply is not on the socket yet).
bool Reachable(const std::string& target, std::chrono::milliseconds timeout) {
    const auto channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    return channel->WaitForConnected(std::chrono::system_clock::now() + timeout);
}

}  // namespace

bool IsSpawnableTarget(const std::string& target) {
    return SocketPathOf(target).has_value();
}

ServerBuildCheck CheckServerBuild(const grpc::Status& status, const v1::ServerInfo& info,
                                  const std::string& target, bool spawned) {
    using Verdict = ServerBuildCheck::Verdict;
    const bool older = status.error_code() == grpc::StatusCode::UNIMPLEMENTED;
    if (!older && !status.ok()) {
        std::string why = status.error_message();
        if (status.error_code() == grpc::StatusCode::UNAUTHENTICATED) {
            why = "the server refused this client's credentials (" + why + ")";
        } else if (status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
            why = "it did not answer in time";
        }
        return {Verdict::kUnverified,
                "could not verify the running server's build: " + why + "; continuing"};
    }
    if (!older && info.abi_tag() == common::AbiTag()) return {};

    const std::string mine = std::string(common::Version()) + " (" + common::AbiTag() + ")";
    std::string message =
        std::string(older ? "the running server is an older build than this client\n"
                          : "the running server is a different build from this client\n") +
        "  client: " + mine + "\n" + "  server: " +
        (older ? std::string("predates the version check")
               : info.version() + " (" + info.abi_tag() + ")") +
        "\n";
    const auto socket = SocketPathOf(target);
    if (spawned) {
        // Rerunning would only start the same binary again.
        const bool overridden = common::LookupEnv("MINIMAL_SERVER_BIN").has_value();
        message += "this client just started it from " + LocateServerBinary() +
                   ", which is that other build: rebuild or reinstall minimal-server" +
                   (overridden ? ", or point MINIMAL_SERVER_BIN at this build's" : "");
    } else if (!socket) {
        message += "the server at " + target + " must run this build (or this client its)";
    } else if (older) {
        message += "stop it -- `kill $(lsof -t " + socket->string() +
                   ")` -- or wait for its idle exit, and run again";
    } else {
        message += "stop it with `kill " + std::to_string(info.pid()) +
                   "` (or wait for its idle exit) and run again";
    }
    return {Verdict::kOther, std::move(message)};
}

std::string SpawnedServerLogPath() { return (common::DataDir() / "server-spawn.log").string(); }

std::string LocateServerBinary() {
    // LookupEnv, not raw getenv: set-but-empty must not resolve to "".
    if (const auto override_bin = common::LookupEnv("MINIMAL_SERVER_BIN")) {
        return *override_bin;
    }

    // Installed layout: <prefix>/bin holds both binaries side by side.
    const auto exe = common::ExecutablePath();
    if (!exe.empty()) {
        const auto sibling = exe.parent_path() / "minimal-server";
        if (ExecutableFile(sibling)) return sibling.string();

        // Build tree: the client sits at <build>/src/client, so three hops up
        // from the executable reach the build root, where the server binary
        // sits beside the plugins it loads -- the same shape BundledPluginDir's
        // probe uses.
        const auto staged = exe.parent_path().parent_path().parent_path() / "src/server" /
                            "minimal-server";
        if (ExecutableFile(staged)) return staged.string();
    }
    return {};
}

bool EnsureServerRunning(const std::string& target, const SpawnOptions& options,
                         const std::function<void(const std::string&)>& progress,
                         bool* spawned) {
    if (spawned != nullptr) *spawned = false;
    const auto say = [&progress](const std::string& line) {
        if (progress) progress(line);
    };

    // First probe, with a short timeout: the common case is a server already
    // running, and no spawn machinery should run on its behalf.
    if (Reachable(target, kServerProbeTimeout)) return true;
    if (!options.enabled) return false;
    if (!IsSpawnableTarget(target)) return false;

    const auto socket_path = SocketPathOf(target);
    const std::string binary = LocateServerBinary();
    if (binary.empty() || !socket_path) return false;

    // The log's parent has to exist before the grandchild's open(O_CREAT),
    // and the socket's before the spawn lock beside it: the server would
    // create both anyway, but these opens happen first -- a missing directory
    // would silently swallow the child's diagnostics entirely.
    {
        std::error_code ec;
        std::filesystem::create_directories(common::DataDir(), ec);
        std::filesystem::create_directories(socket_path->parent_path(), ec);
    }

    SpawnLock spawn_lock(*socket_path);
    if (!spawn_lock.TryAcquire()) {
        say("another minimal client is starting a server at " + target + "; waiting for it");
        if (!spawn_lock.AcquireBy(std::chrono::steady_clock::now() + options.startup_timeout)) {
            say("the other client's server start did not finish within " +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                   options.startup_timeout)
                                   .count()) +
                "s; see " + SpawnedServerLogPath());
            return false;
        }
    }
    // Re-probed under the lock: whoever held it may have just brought the
    // server up. No socket file means nothing listens -- skip the probe's
    // timeout on the common no-race path.
    {
        std::error_code ec;
        if (std::filesystem::exists(*socket_path, ec) && Reachable(target, kServerProbeTimeout)) {
            return true;
        }
    }

    say("no server at " + target + "; starting " + binary);
    const std::string log_path = SpawnedServerLogPath();
    std::error_code size_ec;
    const auto log_offset = std::filesystem::exists(log_path, size_ec)
                                ? std::filesystem::file_size(log_path, size_ec)
                                : std::uintmax_t{0};
    const int status_fd = SpawnDetached(binary, *socket_path, log_path);
    if (status_fd < 0) {
        say("failed to spawn minimal-server");
        return false;
    }
    if (spawned != nullptr) *spawned = true;
    struct CloseFd {
        int fd;
        ~CloseFd() { ::close(fd); }
    } close_status{status_fd};

    // The socket appears only once the server has finished config load, plugin
    // load and the sanity check -- give that the full budget. One channel is
    // reused across the whole poll instead of one per attempt: constructing a
    // channel isn't free (thread pool/resolver/fd setup), and this loop can
    // run for tens of seconds at a 500ms cadence.
    const auto poll_channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    const auto deadline = std::chrono::steady_clock::now() + options.startup_timeout;
    for (;;) {
        if (poll_channel->WaitForConnected(std::chrono::system_clock::now() +
                                            kServerStartupPoll)) {
            return true;
        }
        if (ServerExited(status_fd)) {
            // It is gone: say why now, instead of after the whole timeout.
            say("minimal-server exited during startup:");
            const std::string tail = NewLogTail(log_path, size_ec ? 0 : log_offset);
            if (!tail.empty()) {
                if (progress) progress(tail.substr(0, tail.size() - 1));
            }
            say("(full log: " + log_path + "; or run `minimal-server --check`)");
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }

    say("spawned minimal-server did not become reachable within " +
        std::to_string(
            std::chrono::duration_cast<std::chrono::seconds>(options.startup_timeout).count()) +
        "s; see " + SpawnedServerLogPath());
    return false;
}

}  // namespace minimal::client
