#pragma once

// session-export's pure half: the transcript as one document, and the rows
// the modal offers as start points. No host, no I/O -- what the tests drive.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "minimal/v1/fwd.hpp"

namespace minimal::session_export {

// A whole session as read back -- or its newest messages, when the read was
// bounded: both lists ascending (by seq / at_seq).
struct Transcript {
    std::vector<v1::StoredMessage> messages;
    std::vector<v1::CompactionEvent> compactions;
    // FetchTranscript's `last` stopped the read while the server had older
    // messages: the document says so rather than passing a tail off as the
    // session. (A compaction start leaving messages out is the caller's
    // choice, and its summary heading says so.)
    bool earlier_omitted = false;
    // The session is a run record: retention purged its transcript, so
    // there is nothing to export (the callers refuse it with that reason).
    bool pruned = false;
};

// Where the export begins: the first message, or a compaction -- its summary,
// then every message after the last one it replaced (boundary_seq).
// `compaction` indexes Transcript::compactions.
struct StartPoint {
    std::optional<std::size_t> compaction;
    std::string label;  // the modal row: when, and a preview of what follows
};

// How tool calls and their results are written.
enum class ToolCalls {
    kNone,   // left out
    kBrief,  // one line per call, as the chat's collapsed row reads: "✓ bash $ ls  12ms"
    kFull,   // the call's input and the result's text, verbatim
};

struct ExportOptions {
    bool thinking = false;
    ToolCalls tools = ToolCalls::kFull;
    std::optional<std::size_t> compaction;  // StartPoint::compaction
    bool plain_text = false;                // .txt: the same layout, no markdown
    std::string session_id;                 // the document's title line
};

// "From start" first, then every compaction that folded something, oldest
// first. Skipped ones (a sanity guard refused them) replaced nothing, so
// there is nothing to start from.
std::vector<StartPoint> BuildStartPoints(const Transcript& transcript);

struct Rendered {
    std::string document;
    std::size_t messages = 0;  // emitted after filtering -- what the modal reports
};

// The document. A message left with nothing to show once thinking or tool
// calls are filtered out (a tool-results-only user turn) is dropped whole,
// heading included -- as is every tool-results-only turn in brief mode, whose
// line stands at the call instead. A subagent's report (a spawn_subagent
// result) is words, not activity: brief mode keeps it whole.
Rendered Render(const Transcript& transcript, const ExportOptions& options);

// "<dir>/minimal-<session id>-<YYYYmmdd-HHMMSS>.md", local time.
std::filesystem::path DefaultPath(const std::filesystem::path& dir, const std::string& session_id,
                                  std::int64_t now_unix_ms);

// Whether `path` asks for plain text (a .txt extension, any case).
bool IsPlainText(const std::filesystem::path& path);

}  // namespace minimal::session_export
