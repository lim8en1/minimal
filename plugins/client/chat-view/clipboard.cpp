#include "clipboard.hpp"

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>

#include "minimal/client/sdk/host.hpp"
#include "policy.hpp"

extern char** environ;

namespace minimal::client::chat_view {
namespace {

bool Set(const std::function<const char*(const char*)>& env, const char* name) {
    const char* value = env(name);
    return value != nullptr && *value != '\0';
}

// Closes on scope exit; -1 is "nothing to close".
struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int value) : fd(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { Close(); }
    void Close() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
};

// Writes all of `text` to non-blocking `fd` by `deadline`. False on an error
// (the command exited without reading: EPIPE, SIGPIPE being ignored by the
// client) or when the deadline passed first.
bool WriteAll(int fd, std::string_view text, std::chrono::steady_clock::time_point deadline) {
    while (!text.empty()) {
        const ssize_t n = ::write(fd, text.data(), text.size());
        if (n > 0) {
            text.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno != EAGAIN) return false;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return false;
        pollfd pfd{.fd = fd, .events = POLLOUT, .revents = 0};
        if (::poll(&pfd, 1, static_cast<int>(left.count())) < 0 && errno != EINTR) return false;
    }
    return true;
}

// The exit status of `pid` once it exits by `deadline`; killed (and reaped)
// past it, nullopt then.
std::optional<int> WaitUntil(pid_t pid, std::chrono::steady_clock::time_point deadline) {
    int status = 0;
    for (;;) {
        const pid_t done = ::waitpid(pid, &status, WNOHANG);
        if (done == pid) return status;
        if (done < 0 && errno != EINTR) return std::nullopt;
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(kClipboardCommandPoll);
    }
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return std::nullopt;
}

}  // namespace

std::vector<std::vector<std::string>> ClipboardCommands(
    const std::function<const char*(const char*)>& env) {
    // Over SSH the commands below would reach the remote machine's
    // clipboard (or none); the terminal is the user's.
    if (Set(env, "SSH_CONNECTION") || Set(env, "SSH_TTY")) return {};
#ifdef __APPLE__
    return {{"pbcopy"}};
#else
    std::vector<std::vector<std::string>> commands;
    if (Set(env, "WAYLAND_DISPLAY")) commands.push_back({"wl-copy"});
    if (Set(env, "DISPLAY")) {
        commands.push_back({"xclip", "-selection", "clipboard"});
        commands.push_back({"xsel", "--clipboard", "--input"});
    }
    return commands;
#endif
}

bool RunClipboardCommand(const std::vector<std::string>& argv, std::string_view text,
                         std::chrono::milliseconds timeout) {
    if (argv.empty()) return false;
    std::array<int, 2> pipe_fds{-1, -1};
    if (::pipe(pipe_fds.data()) != 0) return false;
    Fd read_end(pipe_fds[0]);
    Fd write_end(pipe_fds[1]);
    // The child must not inherit the write end, or its stdin never sees EOF.
    if (::fcntl(write_end.fd, F_SETFD, FD_CLOEXEC) != 0) return false;

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    // Any action not registered would leave the child on the TUI's own stdio
    // (or holding the pipe), so a failed one spawns nothing. With fd 0 closed
    // in the parent the pipe's read end IS fd 0: dup2 onto itself keeps it,
    // and closing it would leave the child no stdin at all.
    int registered = 0;
    if (read_end.fd != STDIN_FILENO) {
        registered |= posix_spawn_file_actions_adddup2(&actions, read_end.fd, STDIN_FILENO);
        registered |= posix_spawn_file_actions_addclose(&actions, read_end.fd);
    }
    // Its output would draw over the TUI.
    registered |=
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    registered |=
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (registered != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return false;
    }

    std::vector<char*> raw;
    raw.reserve(argv.size() + 1);
    for (const auto& arg : argv) raw.push_back(const_cast<char*>(arg.c_str()));
    raw.push_back(nullptr);
    pid_t pid = 0;
    const int error = ::posix_spawnp(&pid, raw[0], &actions, nullptr, raw.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0) return false;   // not installed
    read_end.Close();

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    // A blocking write to a command that does not read would outlast the
    // timeout: without O_NONBLOCK the command is not given the text at all.
    const int flags = ::fcntl(write_end.fd, F_GETFL);
    const bool nonblocking =
        flags >= 0 && ::fcntl(write_end.fd, F_SETFL, flags | O_NONBLOCK) == 0;
    const bool written = nonblocking && WriteAll(write_end.fd, text, deadline);
    write_end.Close();   // EOF: the command takes what it read
    const auto status = WaitUntil(pid, deadline);
    return written && status && WIFEXITED(*status) && WEXITSTATUS(*status) == 0;
}

namespace {
constexpr std::string_view kOsc52Open = "\x1b]52;c;";
constexpr std::string_view kOsc52Close = "\x1b\\";   // ST; BEL is the older terminator
}  // namespace

// NOLINTBEGIN(readability-magic-numbers): base64's 6-bit groups (RFC 4648 4).
std::size_t Osc52SequenceBytes(std::size_t text_bytes) {
    return kOsc52Open.size() + (text_bytes + 2) / 3 * 4 + kOsc52Close.size();
}

std::string Osc52Sequence(std::string_view text) {
    static constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out(kOsc52Open);
    out.reserve(Osc52SequenceBytes(text.size()));
    std::size_t i = 0;
    for (; i + 3 <= text.size(); i += 3) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        const auto b1 = static_cast<unsigned char>(text[i + 1]);
        const auto b2 = static_cast<unsigned char>(text[i + 2]);
        out += kAlphabet[b0 >> 2];
        out += kAlphabet[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += kAlphabet[((b1 & 0x0f) << 2) | (b2 >> 6)];
        out += kAlphabet[b2 & 0x3f];
    }
    if (const std::size_t rest = text.size() - i; rest > 0) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        const auto b1 = rest > 1 ? static_cast<unsigned char>(text[i + 1]) : 0;
        out += kAlphabet[b0 >> 2];
        out += kAlphabet[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += rest > 1 ? kAlphabet[(b1 & 0x0f) << 2] : '=';
        out += '=';
    }
    out += kOsc52Close;
    return out;
}
// NOLINTEND(readability-magic-numbers)

ClipboardResult CopyToClipboard(std::string_view text, plugins::HostUi* ui) {
    const auto commands = ClipboardCommands([](const char* name) { return std::getenv(name); });
    // One bound for the whole copy, not one per command: three hung ones
    // would hold the UI thread three times as long.
    const auto deadline = std::chrono::steady_clock::now() + kClipboardCommandTimeout;
    for (const auto& command : commands) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left <= std::chrono::milliseconds::zero()) break;
        if (RunClipboardCommand(command, text, left)) {
            return {ClipboardResult::Route::kCommand, command.front()};
        }
    }
    // The terminal's limit applies to the sequence it reads, base64 ~4/3 the
    // text: measuring the text would let through a sequence the terminal
    // drops silently while the copy reports success. Measured before it is
    // built: a multi-megabyte copy is not encoded only to be refused.
    if (Osc52SequenceBytes(text.size()) > kOsc52MaxBytes) {
        // The sequence's size, which is what the limit is on: the text's
        // own read as under it.
        return {ClipboardResult::Route::kFailed,
                "too large for the terminal's clipboard (" +
                    std::to_string(Osc52SequenceBytes(text.size())) + " bytes encoded, over " +
                    std::to_string(kOsc52MaxBytes / common::kKiB) + " KiB)" +
                    (commands.empty() ? "" : " and no clipboard command took it")};
    }
    const std::string sequence = Osc52Sequence(text);
    if (ui == nullptr || !ui->WriteToTerminal(sequence)) {
        return {ClipboardResult::Route::kFailed,
                std::string(commands.empty() ? "" : "no clipboard command took it and ") +
                    "the terminal could not be written to"};
    }
    return {ClipboardResult::Route::kTerminal, "OSC 52"};
}

}  // namespace minimal::client::chat_view
