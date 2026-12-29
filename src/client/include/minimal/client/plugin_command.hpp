#pragma once

// `minimal plugin ...`: plugin configuration from a shell. With a server
// running, set/unset go through its `plugins` endpoint: validated in the
// server's own process and environment (an "env:" reference resolves against
// its variables, not this shell's), written, and applied. Everything else --
// and every edit when no server runs -- happens in `minimal-server plugin ...`
// (src/server/plugin_cli.hpp; only the server side can open a server plugin
// for its schema), run as a child with the terminal passed through.

#include <string>
#include <vector>

#include <grpcpp/support/status.h>

namespace minimal::client {

// Whether a failed set/unset call to the running server may fall back to
// editing the file here: only when it was refused before any handler ran.
// One cut off, or failed partway, may be applied there (or still applying),
// and a second writer of the same file would race it.
bool PluginEditFallsBack(grpc::StatusCode code);

// `args`: everything after "plugin". Returns the process exit code.
int RunPluginCommand(const std::vector<std::string>& args);

}  // namespace minimal::client
