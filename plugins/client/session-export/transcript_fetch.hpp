#pragma once

// Reads a session back through the sanctioned data path
// (ClientApi::GetMessages), newest page first, into one ascending Transcript:
// the whole of it, or only its newest `last` messages. Blocking: call it from
// the plugin's worker, never the UI thread.

#include <optional>
#include <string>

#include "export_render.hpp"
#include "minimal/client/sdk/host.hpp"

namespace minimal::session_export {

// nullopt: a page failed or timed out, or said more follows and held nothing
// (the caller says so and offers a retry; a partial transcript exported as if
// whole would be a silent lie). A run record's purged transcript comes back
// empty with `pruned` set.
// `last` stops the read there, so its cost is the tail asked for, not the
// session: what a script that wants the end (`| tail`) pays. A `last` below 1
// reads nothing (the server would take a 0 limit as "its default page").
std::optional<Transcript> FetchTranscript(client::plugins::ClientApi& api,
                                          const std::string& session_id,
                                          std::optional<int> last = std::nullopt);

}  // namespace minimal::session_export
