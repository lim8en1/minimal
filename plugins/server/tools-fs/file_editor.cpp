#include "file_editor.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <limits>
#include <optional>
#include <vector>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/policy.hpp"

namespace minimal::tools_fs {
namespace {

struct LoadedFile {
    bool ok = false;
    std::string error;
    std::string content;
};

LoadedFile LoadWholeFile(const std::filesystem::path& path, std::int64_t max_bytes) {
    LoadedFile loaded;

    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        loaded.error = "not a regular file: " + path.string();
        return loaded;
    }

    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        loaded.error = "cannot stat: " + path.string();
        return loaded;
    }
    if (static_cast<std::int64_t>(size) > max_bytes) {
        loaded.error = "file is " + std::to_string(size) + " bytes, over the " +
                        std::to_string(max_bytes) +
                        " byte edit limit -- use a different approach for files this large";
        return loaded;
    }

    // POSIX read, not an ifstream: libc++'s filebuf reports a read error
    // (EIO) as end of file -- eofbit, never badbit -- so the stream could not
    // tell a failed read from a finished one, and the prefix read so far
    // loaded as the whole file, for an edit to write back.
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        loaded.error = "cannot open: " + path.string();
        return loaded;
    }
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    // The stat's size: one allocation for a file that does not grow.
    loaded.content.reserve(static_cast<std::size_t>(size));
    // The size check above is a stat taken BEFORE the open; a file still
    // being appended to (a live log) can be past the cap by the time it is
    // read. The read itself is bounded, and crossing the cap rejects the
    // whole file exactly like the stat path -- never a truncated prefix, which
    // would edit (and write back) only part of the file.
    char chunk[common::kReadChunkBytes];
    for (;;) {
        const ssize_t got = ::read(fd, chunk, sizeof(chunk));
        if (got < 0) {
            if (errno == EINTR) continue;
            loaded.content.clear();
            loaded.error = "cannot read: " + path.string();
            return loaded;
        }
        if (got == 0) break;
        loaded.content.append(chunk, static_cast<std::size_t>(got));
        if (static_cast<std::int64_t>(loaded.content.size()) > max_bytes) {
            loaded.content.clear();
            loaded.error = "file grew past the " + std::to_string(max_bytes) +
                           " byte edit limit while being read -- use a different approach for "
                           "files this large";
            return loaded;
        }
    }
    loaded.ok = true;
    return loaded;
}

// True when the file's line terminator is CRLF: at least one '\n', and EVERY
// one preceded by '\r'. A mixed file is not CRLF -- normalizing it would
// rewrite terminators on lines the caller never named.
bool UsesCrlf(std::string_view text) {
    bool any = false;
    for (std::size_t pos = text.find('\n'); pos != std::string_view::npos;
         pos = text.find('\n', pos + 1)) {
        if (pos == 0 || text[pos - 1] != '\r') return false;
        any = true;
    }
    return any;
}

// Every bare '\n' becomes "\r\n"; an existing "\r\n" is left alone.
// LfToCrlf's output size, counted without building it.
std::size_t CrlfSize(std::string_view text) {
    std::size_t size = text.size();
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) ++size;
    }
    return size;
}

std::string LfToCrlf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) out += '\r';
        out += text[i];
    }
    return out;
}

// Where old_str occurs, counted two ways, because the two questions differ.
// `positions` is every offset it starts at, overlaps included: edit's
// contract is "occurs exactly once", and skipping past a just-found match
// undercounts OVERLAPPING occurrences ("aa" in "aaa" is at offsets 0 and 1;
// skipping to offset 2 sees only one) -- the uniqueness check would pass and
// edit a location the caller never uniquely identified. `replaceable` is
// what replace_all replaces: left to right, never overlapping (one in "aaa").
struct Matches {
    std::size_t positions = 0;
    std::size_t replaceable = 0;
};

// Every offset `needle` starts at in `haystack`, overlaps included, in
// order: Knuth-Morris-Pratt, one linear pass. std::string::find restarts its
// compare at each candidate, so a periodic file and old_str ("aaaa..." in
// "aaaa...") cost file bytes x old_str bytes -- trillions of compares inside
// the edit cap, on the session worker. `fn(pos)` returns false to stop.
class Occurrences {
public:
    explicit Occurrences(std::string_view needle) : needle_(needle), fail_(needle.size(), 0) {
        for (std::size_t i = 1, k = 0; i < needle.size(); ++i) {
            while (k > 0 && needle[i] != needle[k]) k = fail_[k - 1];
            if (needle[i] == needle[k]) ++k;
            fail_[i] = k;
        }
    }

    template <typename Fn>
    void ForEach(std::string_view haystack, const Fn& fn) const {
        if (needle_.empty()) return;
        std::size_t k = 0;
        for (std::size_t i = 0; i < haystack.size(); ++i) {
            while (k > 0 && haystack[i] != needle_[k]) k = fail_[k - 1];
            if (haystack[i] == needle_[k]) ++k;
            if (k == needle_.size()) {
                if (!fn(i + 1 - k)) return;
                k = fail_[k - 1];
            }
        }
    }

private:
    std::string_view needle_;
    std::vector<std::size_t> fail_;
};

Matches FindMatches(std::string_view haystack, std::string_view needle) {
    Matches matches;
    // Also keeps the failure table to what could match: old_str is the
    // model's and unbounded.
    if (needle.empty() || needle.size() > haystack.size()) return matches;
    std::size_t free_from = 0;  // the first offset no counted occurrence covers
    Occurrences(needle).ForEach(haystack, [&](std::size_t pos) {
        ++matches.positions;
        if (pos >= free_from) {
            ++matches.replaceable;
            free_from = pos + needle.size();
        }
        return true;
    });
    return matches;
}

std::string CountText(std::size_t count) {
    return std::to_string(count) + (count == 1 ? " occurrence" : " occurrences");
}

// LoadWholeFile bounds the EXISTING file against max_bytes; it says nothing
// about new_str, which is model-controlled and unbounded. A 1 KB file with a
// 200 MB new_str sailed past the cap on the way in and wrote 200 MB on the
// way out -- the ceiling the header describes as bounding "worst-case memory
// for edit" applies to the result, not just the input. Computed from the
// match count BEFORE the result is built: under replace_all, a file of short
// matches and a large new_str is occurrences x new_str bytes, and building
// that just to measure it is the allocation the cap exists to prevent.
std::optional<std::string> CheckResultSize(std::size_t content_size, std::size_t replaced,
                                           std::size_t old_size, std::size_t new_size,
                                           std::int64_t max_bytes) {
    const auto limit = static_cast<std::uint64_t>(max_bytes);
    // Replaced occurrences never overlap, so they fit inside the content.
    const std::uint64_t kept = content_size - replaced * old_size;
    // Division, not replaced * new_size: that product can overflow for a
    // new_str no file could hold, and anything past the limit is refused.
    if (kept <= limit && (replaced == 0 || new_size <= (limit - kept) / replaced)) {
        return std::nullopt;
    }
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    const bool representable = replaced == 0 || new_size <= (kMax - kept) / replaced;
    return "the edit would produce a file" +
           (representable ? " of " + std::to_string(kept + replaced * new_size) + " bytes,"
                          : std::string()) +
           " over the " + std::to_string(max_bytes) +
           " byte edit limit -- use a different approach for files this large";
}

}  // namespace

EditOutcome FileEditor::Replace(const std::filesystem::path& path, std::string_view old_str,
                                std::string_view new_str, bool replace_all,
                                std::int64_t max_bytes) {
    EditOutcome outcome;

    if (old_str.empty()) {
        outcome.error = "old_str must not be empty";
        return outcome;
    }

    auto loaded = LoadWholeFile(path, max_bytes);
    if (!loaded.ok) {
        outcome.error = loaded.error;
        return outcome;
    }

    Matches matches = FindMatches(loaded.content, old_str);
    // The model writes LF and never sees the \r (every read strips it). In a
    // consistently-CRLF file new_str is therefore always translated to the
    // file's own terminator -- however old_str matched -- since a bare LF
    // line there is a mixed-terminator file nobody asked for. old_str is
    // translated only when its exact bytes miss: a CRLF file never contains
    // a multi-line LF old_str, and "not found" there is a dead end the model
    // cannot see past.
    const bool crlf = UsesCrlf(loaded.content);
    std::string crlf_old;
    std::string crlf_new;
    if (matches.positions == 0 && old_str.find('\n') != std::string_view::npos && crlf) {
        crlf_old = LfToCrlf(old_str);
        matches = FindMatches(loaded.content, crlf_old);
        if (matches.positions > 0) old_str = crlf_old;
    }
    if (matches.positions == 0) {
        // In a mixed file read strips the \r the model would have to send,
        // so "copy exactly" alone was a dead end for an old_str across lines.
        const bool mixed = !crlf && old_str.find('\n') != std::string_view::npos &&
                           loaded.content.find("\r\n") != std::string::npos;
        outcome.error = "old_str not found in " + path.string() +
                        (mixed ? "; the file mixes CRLF and LF line endings, which read does not "
                                 "show, so text across lines may not match -- edit one line at a "
                                 "time"
                               : "; re-read the file and copy the text exactly");
        return outcome;
    }
    if (matches.positions > 1 && !replace_all) {
        // Refusing is the whole point: replacing the first of several matches
        // edits a line the caller never looked at. The replace_all remedy
        // states what it would actually do when overlaps make that fewer
        // than the matches counted.
        outcome.error = "old_str appears " + std::to_string(matches.positions) + " times in " +
                        path.string() +
                        (matches.replaceable == matches.positions
                             ? "; include more surrounding text so it matches once, or set "
                               "replace_all to change every occurrence"
                             : ", overlapping; include more surrounding text so it matches "
                               "once, or set replace_all to replace " +
                                   CountText(matches.replaceable) + ", left to right");
        return outcome;
    }

    const std::size_t to_replace = replace_all ? matches.replaceable : 1;
    // Sized before new_str is translated: the model's new_str is unbounded,
    // and a copy of it was made for an edit that then failed its match or
    // this check.
    if (auto size_error =
            CheckResultSize(loaded.content.size(), to_replace, old_str.size(),
                            crlf ? CrlfSize(new_str) : new_str.size(), max_bytes)) {
        outcome.error = std::move(*size_error);
        return outcome;
    }
    if (crlf) {
        crlf_new = LfToCrlf(new_str);
        new_str = crlf_new;
    }

    // Left to right, resuming after each replacement: what a replacement
    // wrote is never matched again, and overlapping occurrences ("aa" in
    // "aaa") are replaced once, where the first one starts -- the walk
    // FindMatches counted as `replaceable`.
    std::string updated;
    updated.reserve(loaded.content.size() - to_replace * old_str.size() +
                    to_replace * new_str.size());
    std::size_t from = 0;
    std::size_t done = 0;
    Occurrences(old_str).ForEach(loaded.content, [&](std::size_t pos) {
        if (pos < from) return true;   // overlaps one just replaced
        updated.append(loaded.content, from, pos - from);
        updated += new_str;
        from = pos + old_str.size();
        return ++done < to_replace;
    });
    updated.append(loaded.content, from, std::string::npos);

    const auto written = common::write_file(path, updated);
    if (!written.ok) {
        outcome.error = written.error;
        return outcome;
    }

    outcome.ok = true;
    outcome.summary = "Replaced " + CountText(to_replace);
    // Moved, not copied: a large file is held as before and after only.
    outcome.before = std::move(loaded.content);
    outcome.after = std::move(updated);
    return outcome;
}

std::optional<std::string> FileEditor::ReadForDiff(const std::filesystem::path& path,
                                                   std::int64_t max_bytes) {
    auto loaded = LoadWholeFile(path, max_bytes);
    if (!loaded.ok) return std::nullopt;
    return std::move(loaded.content);
}

}  // namespace minimal::tools_fs
