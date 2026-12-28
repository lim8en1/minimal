#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace minimal::tools_fs {

struct EditOutcome {
    bool ok = false;
    std::string error;
    // What changed, echoed back so the model sees the effect. Path-free: the
    // tool appends the path as the model typed it.
    std::string summary;
    // The file's content before and after a successful edit, for the diff
    // display payload. Empty on failure.
    std::string before;
    std::string after;
};

// The mutating half of the `edit` tool, separated from the Tool subclass so the
// semantics are testable without constructing a ToolContext or going through
// the permission machinery.
//
// Reads the whole file (unlike read_window, which streams a window) because
// rewriting requires the full content -- hence the byte cap the caller
// enforces.
class FileEditor {
public:
    // Replaces EXACTLY one occurrence, or every one with `replace_all`. Zero
    // matches is an error, and so are several without `replace_all`,
    // deliberately: "replace the first match" silently edits the wrong line
    // when a string is not unique, and that corruption is very hard to notice
    // in a diff after the fact. `replace_all` replaces left to right, never
    // inside a replacement it just made; of overlapping matches ("aa" in
    // "aaa") only the first is replaced, and the count reported is the count
    // replaced. A result over `max_bytes` is refused before it is built.
    //
    // CRLF: in a file whose every terminator is "\r\n", new_str is written
    // with "\r\n" too, and an LF old_str that only matches once translated is
    // replaced as such. Mixed and LF files are handled byte-exact.
    static EditOutcome Replace(const std::filesystem::path& path, std::string_view old_str,
                               std::string_view new_str, bool replace_all, std::int64_t max_bytes);

    // The file's current content, for diffing an overwrite -- nullopt when
    // there is nothing to diff against (missing, not a regular file, over
    // max_bytes, unreadable).
    static std::optional<std::string> ReadForDiff(const std::filesystem::path& path,
                                                  std::int64_t max_bytes);
};

}  // namespace minimal::tools_fs
