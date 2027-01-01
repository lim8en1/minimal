#pragma once

// Tool output too large for the model's context is cut to a head and a tail,
// and the WHOLE output is spilled to a project-local file the model can page
// through with read or grep: the model reads only text, so "there is more"
// has to be a PATH inside the project root (where read/grep need no prompt),
// not a structured handle. One shape and one note for every tool that cuts
// output -- bash, python, web fetch, and core's global result ceiling.
//
// Layout: <project_root>/.minimal/tool-output/<session_id>/<name>. The
// tool-output dir carries its own `.gitignore` ("*"), scoped to it alone so
// a project that tracks other .minimal/ content is untouched. Each session
// dir keeps only its newest kSpillKeepPerSession files, plus any a spill
// still has open (a background task's, written for as long as it runs); a
// file holds at most kSpillMaxBytes of output (up to 3 bytes more to finish
// a character the cut would tear) and the marker. The dirs under the project root and the
// file itself are never followed through a symlink.

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace minimal::tools {

struct ToolContext;

// Project-relative directory of all spills ("" session id: the dir itself).
std::filesystem::path ToolOutputDir(const std::filesystem::path& project_root,
                                    const std::string& session_id);

// The text cut to at most `cap` bytes: the first quarter and the last three
// quarters (in a long log both the first error and the final status matter),
// both cut on UTF-8 boundaries, with an omission marker between them. Text
// within the cap is returned unchanged.
std::string HeadTail(std::string_view text, std::size_t cap);

// A file written incrementally, opened on the first Append -- so a caller can
// hand one to a stream that may never overflow and nothing touches the disk.
// Not thread-safe; one writer per tool call.
class ToolOutputSpill {
public:
    // `name`: a server-chosen file name (never model-supplied); empty picks a
    // unique one.
    ToolOutputSpill(std::filesystem::path project_root, std::string session_id,
                    std::string name);
    // Named after the call's tool_use_id.
    static ToolOutputSpill For(const ToolContext& ctx);

    ToolOutputSpill(ToolOutputSpill&& other) noexcept;
    ToolOutputSpill& operator=(ToolOutputSpill&&) = delete;
    ToolOutputSpill(const ToolOutputSpill&) = delete;
    ToolOutputSpill& operator=(const ToolOutputSpill&) = delete;
    ~ToolOutputSpill();

    // False once any write failed; later appends are no-ops. Past
    // kSpillMaxBytes the file ends with a marker and later chunks are
    // dropped (truncated(); not a failure).
    bool Append(std::string_view chunk);
    // Closes the file and prunes the session dir. Idempotent.
    void Finish();
    // When the file already exists (an earlier cut of the same result saved
    // the fuller text), points at it instead of overwriting it: later
    // appends are dropped and the note names the existing file. False when
    // there is nothing to adopt.
    bool AdoptExisting();

    bool started() const { return started_; }
    bool ok() const { return started_ && error_.empty(); }
    // The file holds only the first kSpillMaxBytes of what was appended.
    bool truncated() const { return truncated_; }
    const std::string& error() const { return error_; }
    // Project-relative path, as the model should pass it to read.
    std::string RelativePath() const;

    // The note appended after a cut result: where the full output is, or that
    // saving it failed. `shown` and `total` are byte counts.
    std::string Note(std::size_t shown, std::size_t total) const;

private:
    bool Open();

    std::filesystem::path project_root_;
    std::string session_id_;
    std::string name_;
    std::FILE* file_ = nullptr;
    bool started_ = false;
    // Open found no symlink on the spill's dirs: only then may Finish prune
    // them (a refused link would otherwise be followed by the prune).
    bool dir_trusted_ = false;
    bool finished_ = false;
    bool truncated_ = false;
    std::size_t written_ = 0;
    // The last (up to 4) bytes written: whether the file ends inside a
    // character, for the cut at the ceiling.
    std::string tail_;
    std::string error_;
};

// Cuts `text` to `cap` bytes (HeadTail), spilling the whole of it first, and
// appends the note. Within the cap: returned unchanged, nothing written.
std::string CapWithSpill(std::string text, std::size_t cap, ToolOutputSpill& spill);

}  // namespace minimal::tools
