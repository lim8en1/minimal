#include "minimal/client/server_spawn.hpp"

#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include <grpcpp/create_channel.h>

#include "minimal/common/abi_tag.hpp"
#include "minimal/common/bundled_assets.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/env.hpp"
#include "minimal/common/fd_hygiene.hpp"
#include "minimal/common/server_handover.hpp"
#include "minimal/client/connection_policy.hpp"
#include "minimal/client/rpc_policy.hpp"
#include "minimal/v1/session_service.pb.h"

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
    // The error_code form: a deleted cwd must not throw out of a probe.
    if (socket.is_relative()) {
        std::error_code ec;
        auto anchored = std::filesystem::absolute(socket, ec);
        if (!ec) socket = std::move(anchored);
    }
    return socket;
}

// Creates each missing component of `dir` owner-only: by mkdir's mode, not
// the umask -- that is the whole process's, and other threads run meanwhile.
std::error_code MakeOwnerOnlyDirs(const std::filesystem::path& dir) {
    std::error_code ec;
    if (dir.empty() || std::filesystem::is_directory(dir, ec)) return {};
    if (auto parent = MakeOwnerOnlyDirs(dir.parent_path())) return parent;
    if (::mkdir(dir.c_str(), S_IRWXU) != 0 && errno != EEXIST) {
        return {errno, std::generic_category()};
    }
    return {};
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
    // Everything the post-fork code needs is computed HERE: in the
    // multithreaded child nothing may allocate (see the execl comment).
    const std::string argv0 = binary.filename().string();
    // The grandchild closes every descriptor above its status pipe before
    // exec, so the server inherits nothing of this client's (gRPC channel
    // fds, log handles, plugin fds) -- including whatever another client
    // thread opens between here and the exec, which a CLOEXEC sweep taken
    // before the fork could not see. The bound is read now: getrlimit is not
    // on the async-signal-safe list.
    int close_bound = kSpawnInheritedFdCeiling;
    if (rlimit limit{}; ::getrlimit(RLIMIT_NOFILE, &limit) == 0 &&
                        limit.rlim_cur < static_cast<rlim_t>(close_bound)) {
        close_bound = static_cast<int>(limit.rlim_cur);
    }

    int status_pipe[2] = {-1, -1};
    if (::pipe(status_pipe) != 0) return -1;
    // A client started with stdio closed gets pipe ends among fds 0-2, which
    // the grandchild's stdio dup2s below would overwrite: moved above.
    for (int& end : status_pipe) {
        if (end > STDERR_FILENO) continue;
        const int moved = ::fcntl(end, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        const int saved_errno = errno;
        ::close(end);
        end = moved;
        if (moved < 0) {
            for (const int other : status_pipe) {
                if (other >= 0) ::close(other);
            }
            errno = saved_errno;
            return -1;
        }
    }
    // Both ends CLOEXEC in the client (another thread's fork+exec must not
    // inherit them); the grandchild's dup2 below makes its copy inheritable.
    ::fcntl(status_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(status_pipe[1], F_SETFD, FD_CLOEXEC);

    common::PrepareForFork();   // the client's RPC/render threads may be running
    const pid_t middle = ::fork();
    if (middle < 0) {
        const int fork_errno = errno;
        ::close(status_pipe[0]);
        ::close(status_pipe[1]);
        errno = fork_errno;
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
            // No log: /dev/null rather than the client's own stdout/stderr --
            // server output would interleave with the TUI, and a pipe whose
            // reader exits would SIGPIPE the detached server.
            const int null_fd = ::open("/dev/null", O_RDWR);
            int log_fd =
                ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR);
            if (log_fd < 0) log_fd = null_fd;
            // stdin first: null_fd may itself be fd 1 or 2 (the client ran
            // with one closed), which the log's dup2s below then replace.
            if (null_fd >= 0) ::dup2(null_fd, STDIN_FILENO);
            if (log_fd >= 0) {
                ::dup2(log_fd, STDOUT_FILENO);
                ::dup2(log_fd, STDERR_FILENO);
            }
            if (log_fd > STDERR_FILENO && log_fd != null_fd) ::close(log_fd);
            if (null_fd > STDERR_FILENO) ::close(null_fd);
            [[maybe_unused]] const int chdir_rc = ::chdir("/");
            // The write end at a fixed fd, inheritable across exec (dup2
            // clears FD_CLOEXEC on the new descriptor).
            if (status_pipe[1] != kStatusFd) {
                ::dup2(status_pipe[1], kStatusFd);
                ::close(status_pipe[1]);
            } else {
                ::fcntl(kStatusFd, F_SETFD, 0);
            }
            for (int fd = kStatusFd + 1; fd < close_bound; ++fd) ::close(fd);
            ::execl(binary.c_str(), argv0.c_str(), "--listen",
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
    // A waitpid that fails outright (SIGCHLD ignored: ECHILD) leaves status
    // 0 -- no word on the middle child, so the status pipe decides.
    while (::waitpid(middle, &status, 0) < 0 && errno == EINTR) {
    }
    // The intermediate child exits non-zero only when its setsid or second
    // fork failed: no server was started. errno 0 says "no errno to name".
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        ::close(status_pipe[0]);
        errno = 0;
        return -1;
    }
    return status_pipe[0];
}

// True once the server holding the pipe's write end has exited (EOF/HUP),
// waiting up to `wait` for that to happen.
bool ServerExited(int status_fd, std::chrono::milliseconds wait) {
    pollfd entry{status_fd, POLLIN, 0};
    if (::poll(&entry, 1, static_cast<int>(wait.count())) <= 0) return false;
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

// A probe channel of our own: the caller's SessionClient may not exist yet, and
// its channel would connect lazily anyway. Reachable == listening, which is
// what "the server is up" means here (the bind happens after plugin load and
// the sanity check; anything earlier simply is not on the socket yet).
bool Reachable(const std::string& target, std::chrono::milliseconds timeout) {
    const auto channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    return channel->WaitForConnected(std::chrono::system_clock::now() + timeout);
}

// What a plain connect() to the socket file says. gRPC cannot tell "nothing
// there" from "not yet": against a missing or dead socket WaitForConnected
// retries until its deadline, which made every cold start wait out the whole
// probe timeout (twice, with a stale socket file) before spawning.
enum class SocketState {
    kAccepting,  // something listens: the gRPC handshake decides the rest
    kAbsent,     // ENOENT: no server
    kRefused,    // ECONNREFUSED: a stale file a dead server left, or no socket
    kUnknown,    // anything else (a path too long for sun_path, EACCES, ...)
};

SocketState ProbeSocket(const std::filesystem::path& socket_path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::string& path = socket_path.native();
    if (path.size() >= sizeof(address.sun_path)) return SocketState::kUnknown;
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return SocketState::kUnknown;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    // Non-blocking: against a live server whose accept backlog is full, a
    // blocking connect waits (Linux) with no deadline at all. EAGAIN /
    // EINPROGRESS then mean "something listens", for the handshake to judge.
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    int rc = 0;
    do {
        rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    } while (rc != 0 && errno == EINTR);
    const int error = rc == 0 ? 0 : errno;
    ::close(fd);
    if (rc == 0) return SocketState::kAccepting;
    if (error == ENOENT) return SocketState::kAbsent;
    if (error == ECONNREFUSED) return SocketState::kRefused;
    return SocketState::kUnknown;
}

// Which server's socket the path names, across an exit and a fresh bind: the
// socket file's device, inode and status-change time, or nothing when there
// is none. The time tells a replacement apart from the file it replaced
// when the filesystem hands it the freed inode -- a server never touches
// its own socket file once it is up.
struct SocketFile {
    dev_t device;
    ino_t inode;
    std::int64_t changed_s;
    long changed_ns;
    bool operator==(const SocketFile&) const = default;
};

std::optional<SocketFile> SocketFileId(const std::filesystem::path& socket_path) {
    struct stat st {};
    if (::lstat(socket_path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return std::nullopt;
#if defined(__APPLE__)
    const struct timespec& changed = st.st_ctimespec;
#else
    const struct timespec& changed = st.st_ctim;
#endif
    return SocketFile{st.st_dev, st.st_ino, static_cast<std::int64_t>(changed.tv_sec),
                      changed.tv_nsec};
}

// Whether a server answers on `target`: the raw connect rules out an absent
// or dead socket at once; only a socket that accepts -- or one the raw
// connect cannot judge -- gets the gRPC handshake and its timeout.
bool ServerAnswers(const std::string& target, const std::filesystem::path& socket_path,
                   std::chrono::milliseconds timeout) {
    switch (ProbeSocket(socket_path)) {
        case SocketState::kAbsent:
        case SocketState::kRefused:
            return false;
        case SocketState::kAccepting:
        case SocketState::kUnknown:
            break;
    }
    return Reachable(target, timeout);
}

// A single-quoted shell word: the command below is meant to be pasted, and
// a socket path with a space or a `$` must not become two words or an
// expansion.
std::string ShellQuote(const std::string& text) {
    std::string quoted = "'";
    for (const char c : text) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    return quoted + "'";
}

// The pasteable stop command for whatever listens on `socket`.
std::string StopBySocketCommand(const std::filesystem::path& socket) {
    return "kill $(lsof -t " + ShellQuote(socket.string()) + ")";
}

// A descriptor closed with its scope; -1 is none.
struct CloseFd {
    int fd = -1;
    ~CloseFd() {
        if (fd >= 0) ::close(fd);
    }
};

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
                   (overridden ? ", or point MINIMAL_SERVER_BIN at this build's minimal-server" : "");
        // With no pid (a server older than GetServerInfo, or one that did
        // not say) the caller cannot stop the one it started: left running,
        // it answers the next run too. Say how.
        if ((older || info.pid() <= 0) && socket) {
            message += "\nthen stop the server it started -- `" + StopBySocketCommand(*socket) +
                       "` -- or wait for its idle exit";
        }
    } else if (!socket) {
        message += "the server at " + target + " must run this build (or this client its)";
    } else if (older || info.pid() <= 0) {
        // No pid to name: `kill 0` would signal the user's whole process
        // group, so the socket names the process instead.
        message += "stop it -- `" + StopBySocketCommand(*socket) +
                   "` -- or wait for its idle exit, and run again";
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
        // Anchored here: the spawned child chdirs to / before its exec, so a
        // relative path (`build/src/server/minimal-server`) named nothing.
        std::error_code error;
        const auto absolute = std::filesystem::absolute(*override_bin, error);
        return error ? *override_bin : absolute.string();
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
                         bool* spawned, int* liveness) {
    if (spawned != nullptr) *spawned = false;
    if (liveness != nullptr) *liveness = -1;
    const auto say = [&progress](const std::string& line) {
        if (progress) progress(line);
    };

    // ONE budget, taken now, for both waits below -- another client's spawn
    // (the lock) and our own (the poll): independent deadlines let a waited-on
    // lock plus a spawn take twice what the failure message names.
    const auto deadline = std::chrono::steady_clock::now() + options.startup_timeout;
    const auto left_of = [](std::chrono::steady_clock::time_point until) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            until - std::chrono::steady_clock::now());
    };
    // Rounded up: a handover passes what is left of its budget, and a
    // sub-second remainder read "within 0s".
    const auto budget_text = [&options] {
        return std::to_string(
            std::chrono::ceil<std::chrono::seconds>(options.startup_timeout).count());
    };

    // First probe: the common case is a server already running, and no spawn
    // machinery should run on its behalf. A non-unix target has no socket
    // file to look at, only the handshake.
    const auto socket_path = SocketPathOf(target);
    // Within the budget, as every later wait is; floored, so a caller with
    // almost none left still gets one real handshake.
    const auto probe_timeout = std::clamp(left_of(deadline), kServerSpawnPollInterval,
                                          kServerProbeTimeout);
    if (!socket_path) return Reachable(target, probe_timeout);
    if (ServerAnswers(target, *socket_path, probe_timeout)) return true;
    if (!options.enabled) return false;

    const std::string binary = LocateServerBinary();
    if (binary.empty()) {
        // Said here: the caller's own message ("start one with ...") does not
        // tell a missing install from a server that failed.
        say("could not find minimal-server next to this client; set MINIMAL_SERVER_BIN to "
            "its path");
        return false;
    }

    // The log's parent has to exist before the grandchild's open(O_CREAT),
    // and the socket's before the spawn lock beside it: the server would
    // create both anyway, but these opens happen first -- a missing directory
    // would silently swallow the child's diagnostics entirely.
    // Owner-only, as the server makes them (rpc/server.cpp): made here
    // first, they are the ones it keeps.
    {
        const std::filesystem::path dirs[] = {common::DataDir(), socket_path->parent_path()};
        for (const auto& dir : dirs) {
            if (const auto error = MakeOwnerOnlyDirs(dir)) {
                say("could not create " + dir.string() + ": " + error.message());
            }
        }
    }

    common::SpawnLock spawn_lock(*socket_path);
    bool waited = false;   // on another client's start: what a spent budget went to
    if (!spawn_lock.TryAcquire()) {
        waited = true;
        // The lock is held by a client starting a server or by a server
        // shutting down (it takes the lock for its teardown).
        say("a server is starting or shutting down at " + target + "; waiting for it");
        if (!spawn_lock.AcquireBy(deadline, kServerSpawnPollInterval)) {
            say("the server start or shutdown there did not finish within " + budget_text() +
                "s; see " + SpawnedServerLogPath());
            return false;
        }
    }
    // Re-probed under the lock: whoever held it may have just brought the
    // server up. Free on the common no-race path: the raw connect answers
    // ENOENT (or ECONNREFUSED for a stale socket file) at once. Within what
    // is left of the budget -- and nothing is spawned once it is spent: a
    // server started after the failure was reported would outlive it.
    if (ServerAnswers(target, *socket_path, std::clamp(left_of(deadline), kServerSpawnPollInterval,
                                                       kServerProbeTimeout))) {
        return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
        // Only a wait on another client's start is that client's to answer
        // for: without one, the budget went to probing a server that never
        // answered, and none was started.
        say(waited ? "the server start or shutdown there did not finish within " +
                         budget_text() + "s; see " + SpawnedServerLogPath()
                   : "no server answered at " + target + " within the startup budget (" +
                         budget_text() + "s); none was started");
        return false;
    }

    say("no server at " + target + "; starting " + binary);
    const std::string log_path = SpawnedServerLogPath();
    std::error_code size_ec;
    const auto log_offset = std::filesystem::exists(log_path, size_ec)
                                ? std::filesystem::file_size(log_path, size_ec)
                                : std::uintmax_t{0};
    const int status_fd = SpawnDetached(binary, *socket_path, log_path);
    if (status_fd < 0) {
        const int spawn_errno = errno;
        say(spawn_errno != 0 ? "failed to spawn minimal-server: " + std::string(std::strerror(spawn_errno))
                             : std::string("failed to spawn minimal-server: its detached start failed"));
        return false;
    }
    if (spawned != nullptr) *spawned = true;
    CloseFd close_status{status_fd};

    // The socket appears only once the server has finished config load, plugin
    // load and the sanity check. Polled with a raw connect, not a gRPC
    // channel: a reused channel backs off between failed connects (~1 s,
    // growing), so a server that bound late was noticed late -- or after the
    // deadline. The wait between polls is a poll() on the liveness pipe, so
    // an exit is noticed the moment it happens.
    for (;;) {
        if (const auto state = ProbeSocket(*socket_path);
            state == SocketState::kAccepting || state == SocketState::kUnknown) {
            // Bound (or not judgeable by a raw connect): one handshake, within
            // what is left of the budget -- none left, none tried.
            const auto left = left_of(deadline);
            if (left.count() > 0 && Reachable(target, std::min(left, kServerProbeTimeout))) {
                if (liveness != nullptr) *liveness = std::exchange(close_status.fd, -1);
                return true;
            }
        }
        if (ServerExited(status_fd, kServerSpawnPollInterval)) {
            // It is gone: say why now, instead of after the whole timeout.
            const std::string tail = NewLogTail(log_path, size_ec ? 0 : log_offset);
            if (tail.empty()) {
                say("minimal-server exited during startup before it logged a reason");
            } else {
                say("minimal-server exited during startup:");
                // One progress line per log line: each gets the caller's prefix.
                std::size_t start = 0;
                while (start < tail.size()) {
                    const auto end = tail.find('\n', start);
                    say(tail.substr(start, end == std::string::npos ? end : end - start));
                    if (end == std::string::npos) break;
                    start = end + 1;
                }
            }
            say("(full log: " + log_path + "; or run `minimal-server --check`)");
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }

    say("spawned minimal-server did not become reachable within " + budget_text() + "s; see " +
        SpawnedServerLogPath());
    return false;
}

grpc::Status ReconnectServer(SessionClient& client, const std::string& target,
                             const SpawnOptions& options,
                             const std::function<void(const std::string&)>& progress) {
    // Why none was reached is what the spawn said last (it exited, did not
    // come up in time, ...).
    std::string last;
    // A server started here: its liveness pipe kept until the hold is in,
    // as ConnectAndHold keeps it.
    CloseFd liveness;
    const bool reachable = EnsureServerRunning(
        target, options,
        [&progress, &last](const std::string& line) {
            last = line;
            if (progress) progress(line);
        },
        nullptr, &liveness.fd);
    if (!reachable) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE,
                            last.empty() ? "no server is running at " + target : last);
    }
    return client.Reconnect(kChannelConnectTimeout);
}

bool IsServerDraining(const grpc::Status& status) {
    return status.error_code() == grpc::StatusCode::UNAVAILABLE &&
           status.error_details() == common::kServerDrainingDetail;
}

HeldConnection ConnectAndHold(const std::string& target, const SpawnOptions& options,
                              const std::function<void(const std::string&)>& progress) {
    const auto say = [&progress](const std::string& line) {
        if (progress) progress(line);
    };
    // ONE budget for reaching a server, handovers included: every wait for a
    // server to come up or to go is clipped to what is left of it. The
    // connect and the hold of a server already reached have their own
    // bounds: it answered, and a spent budget must not fail it.
    const auto deadline = std::chrono::steady_clock::now() + options.startup_timeout;
    const auto left = [&deadline] {
        return std::max(std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()),
                        std::chrono::milliseconds::zero());
    };
    // Less than one poll left is none: an attempt in it spawns a server it
    // cannot wait for, and reports the wrong reason.
    const auto spent = [&left] { return left() < kServerSpawnPollInterval; };
    const auto budget_text = [&options] {
        return std::to_string(
            std::chrono::ceil<std::chrono::seconds>(options.startup_timeout).count());
    };
    const auto socket_path = SocketPathOf(target);
    HeldConnection out;
    const auto handover_timed_out = [&](const std::string& why) {
        say(why);
        out.client.reset();
        out.reachable = false;
        out.connected = false;
        out.handover_timed_out = true;
        out.hold = grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, why);
        return out;
    };
    const auto shutdown_timed_out = [&] {
        return handover_timed_out("the server at " + target +
                                  " did not finish shutting down within " + budget_text() + "s");
    };
    for (int handovers = 0;; ++handovers) {
        SpawnOptions attempt = options;
        attempt.startup_timeout = left();
        // Kept until the hold below is in (or failed), then closed: the
        // server then knows this client is done with its first-client wait.
        CloseFd liveness;
        out.reachable =
            EnsureServerRunning(target, attempt, progress, &out.spawned, &liveness.fd);
        // Which server the channel below can reach: the socket file as it is
        // BEFORE the channel exists, so a server that turns the hold away is
        // this one or a later one -- never one older than the snapshot. Taken
        // after the hold, a replacement bound meanwhile would be waited on as
        // the exiting server until the budget ran out.
        // Assigned, not a `?:` with std::nullopt: through that GCC 13 loses
        // the optional's engaged flag and warns its payload is read unset.
        std::optional<SocketFile> reached_socket;
        if (socket_path) reached_socket = SocketFileId(*socket_path);
        out.client = std::make_shared<SessionClient>(target);
        out.connected = out.reachable && out.client->WaitForConnected(kChannelConnectTimeout);
        out.hold = out.connected
                       ? out.client->HoldServer(kPresenceConfirmDeadline)
                       : grpc::Status(grpc::StatusCode::UNAVAILABLE, "not connected");
        // Gone between the probe and the hold: refused as draining, or the
        // transport found nothing there any more (UNAVAILABLE, or a channel
        // that never connected to a server the probe had just reached). Not
        // a server this attempt started: that one is reported as it is.
        const bool gone = out.reachable && !out.spawned &&
                          (!out.connected || out.hold.error_code() == grpc::StatusCode::UNAVAILABLE);
        if (!gone || !socket_path || handovers >= kMaxServerHandovers) return out;
        // Turned away with nothing left of the budget to wait in: the server
        // did not finish leaving in time -- not the stale refusal.
        if (spent()) return shutdown_timed_out();
        // An exiting server holds the spawn lock until it is gone: once the
        // lock is ours, the socket names nothing or the next server, and
        // EnsureServerRunning reaches or starts it.
        out.client.reset();
        const bool draining = IsServerDraining(out.hold);
        say("the server at " + target + (draining ? " is shutting down" : " went away") +
            "; waiting to reach the next one");
        common::SpawnLock lock(*socket_path);
        if (!lock.AcquireBy(deadline, kServerSpawnPollInterval)) return shutdown_timed_out();
        // Unless it could not take the lock: a shutdown by signal that gave
        // up waiting for it, or a lock file that would not open. The lock is
        // then free while that server still listens, and probing it again
        // would only be turned away again -- every handover spent on one
        // exit. Its listener closes as it goes, taking the socket file: wait
        // for that, within the budget.
        const auto still_exiting = [&] {
            return reached_socket && SocketFileId(*socket_path) == reached_socket &&
                   ProbeSocket(*socket_path) == SocketState::kAccepting;
        };
        if (still_exiting()) {
            // Not refused as draining: a server that is not leaving (its
            // connect or hold failed on the transport) keeps listening, and
            // waiting for it to close spent the whole budget under the spawn
            // lock. Probed again instead, within kMaxServerHandovers.
            if (!draining) continue;
            say("the server at " + target + " still listens; waiting for it to close");
        }
        while (still_exiting()) {
            if (spent()) return shutdown_timed_out();
            std::this_thread::sleep_for(std::min(left(), kServerSpawnPollInterval));
        }
        // Gone at the last moment: no budget is left to reach the next one,
        // and an attempt without any would only misreport why.
        if (spent()) {
            return handover_timed_out("the server at " + target +
                                      " shut down, but no time was left of the " +
                                      budget_text() + "s to reach the next one");
        }
    }
}

}  // namespace minimal::client
