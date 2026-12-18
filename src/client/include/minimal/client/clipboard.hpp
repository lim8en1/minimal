#pragma once

// Putting text on the user's clipboard from the TUI. The client usually runs
// on the machine the user sits at, where the system's clipboard command
// (pbcopy, wl-copy, xclip, xsel) is reliable and says whether it worked. Over
// SSH that command would fill the REMOTE machine's clipboard, so there -- and
// whenever no command is available or it fails -- the terminal is asked
// instead with OSC 52, which works through SSH but cannot report back (some
// terminals ignore it unless allowed; tmux needs `set-clipboard on`).

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace minimal::client {

// How a copy went: through which route, for the notice that tells the user.
struct ClipboardResult {
    enum class Route {
        kCommand,   // a clipboard command took it and exited 0
        kTerminal,  // sent as OSC 52; the terminal does not confirm
        kFailed,    // neither route could take it (`detail` says why)
    };
    Route route = Route::kFailed;
    std::string detail;   // the command's name, or why it failed
};

// The clipboard commands to try, in order, for an environment read through
// `env` (getenv's contract: null when unset). Empty under SSH -- a remote
// clipboard is not the user's -- and where none applies.
std::vector<std::vector<std::string>> ClipboardCommands(
    const std::function<const char*(const char*)>& env);

// Runs `argv` (PATH-searched) with `text` on its stdin and its output
// discarded. True when it exited 0 within `timeout`; a slower one is killed.
bool RunClipboardCommand(const std::vector<std::string>& argv, std::string_view text,
                         std::chrono::milliseconds timeout);

// The OSC 52 sequence that sets the clipboard ("c") to `text`, base64'd.
std::string Osc52Sequence(std::string_view text);

// Copies `text`: the first of ClipboardCommands(getenv) that succeeds, else
// OSC 52 written to stdout (the terminal the TUI draws on). UI thread: the
// OSC 52 bytes go out between frames, never inside one.
ClipboardResult CopyToClipboard(std::string_view text);

}  // namespace minimal::client
