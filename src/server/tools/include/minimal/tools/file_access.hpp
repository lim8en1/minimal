#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace minimal::tools {

// The markers read_window appends to a cut line. Not file content: exposed so
// a tool's description can quote them exactly as they are emitted.
std::string LineTruncatedMarker();     // a line over max_line_length
std::string NulTruncatedMarker();      // a line cut at a NUL byte past the sniff

struct FileWindow {
    std::vector<std::string> lines;
    int start_line = 0;  // 1-based, inclusive; 0 when nothing was returned
    int end_line = 0;    // 1-based, inclusive
    // Counting is 64-bit: total_lines walks every line of the file, and an
    // int overflows (UB) past 2^31 lines -- a large generated/minified file
    // is exactly the input a user points `read` at.
    std::int64_t total_lines = 0;
    bool truncated = false;  // content exists past end_line
    bool is_binary = false;
    bool ok = false;
    std::string error;
};

// Reads a line window out of an already-confined absolute path.
//
// Confinement is NOT performed here. The caller resolves the path through
// path_confinement::confine first, which keeps path safety in exactly one place
// and leaves this independently testable.
//
// Memory is proportional to `limit`, not to file size -- only the requested
// window is retained -- which is what makes reading a million-line file safe.
// A `limit` of 0 (or below) is the exception: it reads to the end of the
// file, so a caller passing on a model's window bounds it first (the read
// tool refuses a negative limit and clamps the rest to its ceiling).
// Time is still O(file), because `total_lines` requires reaching the end. That
// cost buys the pagination hint the model needs to ask for the next page; an
// "optimization" that stops early would have to report a total it cannot know.
//
// Binary files are refused rather than dumped into the model's context as
// mojibake: detection is a NUL byte within the first 8 KiB, which is what
// separates real text from anything with an encoded payload in practice. A NUL
// deeper in the file cannot trigger that sniff; it truncates the line it sits
// in at the C-string boundary, so that line carries a visible marker instead
// of looking like a real short line.
//
// Lines longer than max_line_length are truncated with a visible marker rather
// than silently, so the model can tell the difference between a short line and
// a clipped one.
FileWindow read_window(const std::filesystem::path& confined_abs_path, int offset_1based, int limit,
                        int max_line_length);

}  // namespace minimal::tools
