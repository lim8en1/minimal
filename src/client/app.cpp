// `minimal` entry point: TUI by default, headless with `minimal run`.
//
// The headless mode is not a TUI flag bolted on -- it is a separate client against
// the same SessionService, and the reason PermissionRunMode::AllowOnly exists.
// Building it first is what proves the proto is a real boundary rather than a
// TUI-shaped hole, and it is the natural end-to-end test harness.

// The `minimal` executable's entry point: argument parsing, logging setup, and
// dispatch to the headless paths (headless.cpp) or the TUI (tui_app.cpp).

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include "client_entry.hpp"
#include "minimal/client/cli_args.hpp"
#include "minimal/client/plugin_command.hpp"
#include "minimal/client/startup_warnings.hpp"
#include "minimal/client/status_bar_command.hpp"
#include "minimal/common/abi_tag.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/logging_setup.hpp"

using namespace minimal::client::app;   // the ExitCode values

namespace {

// A command-line mode's exit code, once it has written all it will: 74 when
// stdout refused any of it. Every write to stdout goes through stdio, whose
// error indicator latches the first failure, and the flush here sends the
// buffered tail. Exit 0 with the answer lost read as success to a script
// (`minimal run ... > full-disk`, a `minimal plugin call` piped into a
// reader that died). SIGPIPE is ignored (main), so a gone reader is a
// failed write here, not a killed process.
int OutputChecked(const int code) {
    errno = 0;
    const bool flush_failed = std::fflush(stdout) != 0;
    if (!flush_failed && std::ferror(stdout) == 0) return code;
    if (flush_failed && errno != 0) {
        std::fprintf(stderr, "minimal: the output was lost: writing to stdout failed: %s\n",
                     std::strerror(errno));
    } else {
        std::fprintf(stderr, "minimal: the output was lost: writing to stdout failed\n");
    }
    return kOutputLost;
}

}  // namespace

int main(int argc, char** argv) {
    // Matches the server's process-wide disposition: the client writes to
    // gRPC sockets and to stdout -- which a piped script may close early --
    // and neither should kill the process by default disposition. stdout
    // writes after that simply fail; the run completes and the exit status
    // goes where it can.
    std::signal(SIGPIPE, SIG_IGN);

    // `minimal plugin ...` / `minimal status-bar` / `minimal sessions` /
    // `minimal group` / `minimal watch`: subcommands, not flags (plugin_command.hpp,
    // plugin_rpc_command.cpp, status_bar_command.hpp, sessions_command.cpp). Their stdout is their
    // output, so logging goes to the client log and stderr -- configured
    // first, like everything else, and inside the same safety net: a throw
    // (no $HOME, a broken file) is a message and an exit code, not SIGABRT.
    // sessions, group and watch take their common flags ahead of the name too
    // (`minimal --no-autospawn sessions list`): FindSubcommand moves them
    // behind it.
    if (const auto subcommand = minimal::client::FindSubcommand(argc, argv)) {
        const bool plugin_command = subcommand->name == "plugin";
        const bool sessions_command = subcommand->name == "sessions";
        const bool group_command = subcommand->name == "group";
        const bool watch_command = subcommand->name == "watch";
        try {
            minimal::common::LoggingOptions logging;
            logging.console_stderr = true;
            // No data dir (no $HOME, a relative override) only costs the log
            // file: the subcommand itself says what it needs, and its --help
            // needs nothing -- failing here made help exit 70.
            try {
                logging.path = (minimal::common::DataDir() / "log" / "client.log").string();
            } catch (const std::exception&) {   // stderr only, then
            }
            const auto logging_error = minimal::common::ConfigureLogging(logging);
            if (!logging_error.empty()) {
                minimal::common::DefaultLogger().warn("logging: {}", logging_error);
            }
            const std::vector<std::string>& args = subcommand->args;
            if (sessions_command) return OutputChecked(RunSessionsCommand(args));
            if (group_command) return OutputChecked(RunGroupCommand(args));
            if (watch_command) return OutputChecked(RunWatch(args));
            if (!plugin_command) return OutputChecked(minimal::client::RunStatusBarCommand(args));
            return OutputChecked(IsPluginRpcCommand(args)
                                     ? RunPluginRpcCommand(args)
                                     : minimal::client::RunPluginCommand(args));
        } catch (const std::exception& error) {
            std::fprintf(stderr, "minimal: internal error: %s\n", error.what());
            return OutputChecked(kInternalError);   // 74 wins, whatever else it exits with
        } catch (...) {
            std::fprintf(stderr, "minimal: internal error (non-standard exception)\n");
            return OutputChecked(kInternalError);
        }
    }

    const auto parsed = minimal::client::ParseArgs(argc, argv);
    // `minimal run`'s help and errors show run's flags, the TUI's the overview.
    const auto usage = [&parsed] {
        return parsed.run ? minimal::client::RunUsageText() : minimal::client::UsageText();
    };
    switch (parsed.action) {
        case minimal::client::ParsedArgs::Action::Version:
            std::printf("minimal %s\n", minimal::common::Version());
            return OutputChecked(kOk);
        case minimal::client::ParsedArgs::Action::Usage:
            std::fputs(usage().c_str(), stdout);
            return OutputChecked(kOk);
        case minimal::client::ParsedArgs::Action::Error:
            std::fprintf(stderr, "%s\n\n", parsed.error.c_str());
            std::fputs(usage().c_str(), stderr);
            return kUsage;
        case minimal::client::ParsedArgs::Action::Headless:
        case minimal::client::ParsedArgs::Action::Tui:
            break;
    }

    // --workdir: into it before anything reads the current directory, so
    // every later step -- the project root, trust, the command catalog --
    // sees exactly what starting there would have shown.
    if (!parsed.workdir.empty()) {
        std::error_code ec;
        std::filesystem::current_path(parsed.workdir, ec);
        if (ec) {
            std::fprintf(stderr, "minimal: --workdir %s: %s\n", parsed.workdir.c_str(),
                         ec.message().c_str());
            return kUsage;
        }
    }

    // LOGGING BEFORE ANYTHING ELSE LOGS: until ConfigureLogging runs,
    // DefaultLogger writes to spdlog's console default, and an out-of-band
    // stdout/stderr write
    // desyncs the alternate screen the same way a resize does (see RunTui);
    // headless stdout carries JSONL. So client logs go to a rotating FILE
    // under the data dir, never the terminal. Configured after the
    // usage/version exits above -- those print to stdout on purpose -- and
    // before any client code runs, per the ordering contract in
    // logging_setup.hpp.
    // A safety net for anything that throws before its own catch can run --
    // DataDir()/ConfigDir() with no $HOME, plugin discovery, BuildTuiEnvironment
    // -- none of which has entered the terminal's raw/alt-screen mode yet, so
    // there is nothing to restore; this only turns a bare SIGABRT (exit 134)
    // into a clean message and exit code. RunTui has its own inner try/catch
    // around screen.Loop() for throws *during* the TUI (see its shutdown_tui).
    // Whether the log below is in place: before that, DefaultLogger is
    // spdlog's stdout console logger, and the catches must not put a line
    // on headless stdout (a DataDir() throw lands there first).
    bool logging_configured = false;
    // A run's output that was lost exits 74 even when it then throws (the
    // README's exit-code rule); the TUI's stdout is the terminal.
    const bool headless = parsed.action == minimal::client::ParsedArgs::Action::Headless;
    try {
        minimal::common::LoggingOptions logging;
        logging.path = (minimal::common::DataDir() / "log" / "client.log").string();
        // File-only: the client owns the terminal, and headless stdout carries
        // JSONL. If the file cannot be opened, ConfigureLogging degrades to
        // stderr rather than dropping every message...
        logging.console = false;
        // ...except under the TUI, whose alternate screen a stderr line would
        // desync: there an unopenable log is said once, now, before the
        // screen is taken, and the run logs nothing.
        const bool tui = parsed.action == minimal::client::ParsedArgs::Action::Tui;
        logging.stderr_fallback = !tui;
        const auto logging_error = minimal::common::ConfigureLogging(logging);
        logging_configured = true;
        // What startup logs at warn+ reaches the terminal too, before the
        // screen is taken (TuiApp::Run releases it).
        if (tui) minimal::client::HoldStartupWarnings();
        if (!logging_error.empty() && tui) {
            std::fprintf(stderr, "minimal: logging: %s\n", logging_error.c_str());
        } else if (!logging_error.empty()) {
            minimal::common::DefaultLogger().warn("logging: {}", logging_error);
        }

        if (headless) {
            return OutputChecked(minimal::client::app::RunHeadless(parsed.headless));
        }
        return minimal::client::app::RunTui(parsed);
    } catch (const std::exception& error) {
        // A TUI start that threw before TuiApp::Run released the held
        // warnings: they may say why. First, so this error is not held too.
        minimal::client::ReleaseStartupWarnings();
        if (logging_configured) {
            minimal::common::DefaultLogger().error("main: escaping exception: {}", error.what());
        }
        std::fprintf(stderr, "minimal: internal error: %s\n", error.what());
        return headless ? OutputChecked(kInternalError) : kInternalError;
    } catch (...) {
        minimal::client::ReleaseStartupWarnings();
        if (logging_configured) {
            minimal::common::DefaultLogger().error("main: escaping non-standard exception");
        }
        std::fprintf(stderr, "minimal: internal error (non-standard exception)\n");
        return headless ? OutputChecked(kInternalError) : kInternalError;
    }
}
