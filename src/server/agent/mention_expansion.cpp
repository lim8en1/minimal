#include "minimal/agent/mention_expansion.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "minimal/tools/file_access.hpp"
#include "minimal/tools/path_confinement.hpp"
#include "minimal/common/units.hpp"
#include "minimal/agent/policy.hpp"

namespace minimal::agent {

namespace {

// Per-mention caps (agent/policy.hpp). A file is NEVER split across blocks --
// fragments would read as separate documents the model cannot reassemble; one
// bounded block with a visible note is the whole contract.
// First line of every <file-tree> frame: the listing lines are
// project-root-relative, not relative to the mentioned directory, and the
// note is what makes the frame self-describing about that (a model joining
// the path attribute onto already-prefixed lines would mis-call a file tool).
// Names no tool: which one reads files is a plugin's.
constexpr std::string_view kTreePathNote =
    "[paths are relative to the project root -- use them as-is]";
// After the frames of a message whose mention budget ran out: a token left
// verbatim otherwise reads as a reference to nothing.
constexpr std::string_view kBudgetNoteTail =
    " left unexpanded: this message's @-mention budget is spent, so they may exist]";

bool IsWhitespace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// The typed path goes into a quoted attribute: a '"' or '>' in it must not
// end the frame's tag early, nor a control byte break it across lines.
std::string EscapeAttribute(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default:
                if (std::iscntrl(static_cast<unsigned char>(c)) == 0) out += c;
                break;
        }
    }
    return out;
}

struct Token {
    std::size_t begin;  // index of the '@'
    std::size_t end;    // one past the last path character
};

std::optional<Token> NextToken(std::string_view text, std::size_t from) {
    for (std::size_t i = from; i < text.size(); ++i) {
        if (text[i] != '@') continue;
        // Mid-word '@' is prose (email addresses), not a mention: the token must
        // open at the start of the text or right after whitespace.
        if (i != 0 && !IsWhitespace(text[i - 1])) continue;
        std::size_t j = i + 1;
        while (j < text.size() && !IsWhitespace(text[j])) ++j;
        if (j == i + 1) continue;  // a bare '@' is not a token
        return Token{i, j};
    }
    return std::nullopt;
}

// The path attribute carries the reference AS TYPED (minus '@'): it is what the
// user pointed at, which is the honest label whether the path was relative or
// reached outside project_root.
std::string FrameFile(const std::string& path_attr, const tools::FileWindow& window) {
    std::string out = "<file path=\"" + EscapeAttribute(path_attr) + "\">\n";
    for (const auto& line : window.lines) {
        out += line;
        out += '\n';
    }
    // Neutral wording: which tool reads files is a plugin's (and an alias may
    // rename it); core's text names none.
    if (window.truncated) {
        out += "[truncated: showing lines " + std::to_string(window.start_line) + "-" +
               std::to_string(window.end_line) + " of " + std::to_string(window.total_lines) +
               " -- read the file for the rest]\n";
    }
    out += "</file>";
    return out;
}

// A name a listing line can carry: no leading dot (hidden), and no control
// character -- a newline in a name would forge listing lines of its own.
bool Listable(const std::string& name) {
    if (name.empty() || name.front() == '.') return false;
    return std::none_of(name.begin(), name.end(), [](char c) {
        return std::iscntrl(static_cast<unsigned char>(c)) != 0;
    });
}

// True when `dir` holds an entry a listing would show.
bool HasListable(const std::filesystem::path& dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (Listable(it->path().filename().string())) return true;
    }
    return false;
}

// True when `dir` resolves inside `canonical_root`.
bool ResolvesInside(const std::filesystem::path& dir, const std::filesystem::path& canonical_root) {
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(dir, ec);
    if (ec) return false;
    const std::filesystem::path rel = canonical.lexically_relative(canonical_root);
    return !rel.empty() && *rel.begin() != "..";
}

// Depth- and entry-bounded listing, one relative path per line, sorted per
// directory so the output is deterministic (a directory the cap cuts lists
// its first names in that order). Returns false once the entry cap
// forced a stop. Symlinks to directories are followed (is_directory follows
// them) only while they resolve inside the project: a mention never inlines
// material from outside it, entry names included. The depth cap is what
// keeps a symlink loop from recursing forever; `depth_cut` says it left a
// directory unlisted.
bool AppendTree(std::string& out, const std::filesystem::path& dir,
                const std::filesystem::path& canonical_root, const std::string& rel_prefix,
                int depth, std::size_t& count, bool& depth_cut) {
    std::error_code ec;
    // Holds only what the entry cap can reach: the first names, in order,
    // up to one past what is left of the cap (that one says the listing is
    // cut). A directory of a million names is still read through -- the
    // first names in order are not known before -- but never held whole, so
    // its memory is the cap's, and the cut is the same on every filesystem.
    // Unlistable names (Listable) are not held either.
    const std::size_t keep = kMentionTreeMaxEntries - std::min(count, kMentionTreeMaxEntries) + 1;
    std::set<std::filesystem::path> entries;
    // increment(ec), not range-for: the range-for's operator++ throws on an
    // error the constructor's `ec` never sees.
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!Listable(it->path().filename().string())) continue;
        if (entries.size() == keep && !(it->path() < *entries.rbegin())) continue;
        entries.insert(it->path());
        if (entries.size() > keep) entries.erase(std::prev(entries.end()));
    }
    if (ec) {
        // Said, so an unreadable directory does not read as an empty one;
        // the branch stops here and the rest of the listing goes on.
        out += "[could not list " + (rel_prefix.empty() ? std::string("this directory")
                                                         : rel_prefix) + "]\n";
        return true;
    }
    for (const auto& path : entries) {
        if (count >= kMentionTreeMaxEntries) {
            out += "[truncated: " + std::to_string(kMentionTreeMaxEntries) + " entries shown]\n";
            return false;
        }
        const std::string name = path.filename().string();
        std::error_code type_ec;
        const bool is_dir = std::filesystem::is_directory(path, type_ec);
        out += rel_prefix + name + (is_dir ? "/" : "") + "\n";
        ++count;
        if (is_dir && ResolvesInside(path, canonical_root)) {
            if (depth >= kMentionTreeMaxDepth) {
                // Only a directory with something to show was cut.
                depth_cut = depth_cut || HasListable(path);
            } else if (!AppendTree(out, path, canonical_root, rel_prefix + name + "/", depth + 1,
                                   count, depth_cut)) {
                return false;
            }
        }
    }
    return true;
}

std::string FrameTree(const std::string& path_attr, const std::filesystem::path& dir,
                      const std::filesystem::path& project_root, const std::string& rel_prefix) {
    std::string listing;
    std::size_t count = 0;
    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(project_root, ec);
    if (ec) {
        listing = "[could not list this directory]\n";
    } else {
        bool depth_cut = false;
        // A listing the depth cap cut says so, or it reads as complete.
        if (AppendTree(listing, dir, canonical_root, rel_prefix, /*depth=*/1, count, depth_cut) &&
            depth_cut) {
            listing += "[truncated: entries more than " + std::to_string(kMentionTreeMaxDepth) +
                       " levels deep not shown]\n";
        }
    }
    std::string out = "<file-tree path=\"" + EscapeAttribute(path_attr) + "\">\n";
    // Always-on, self-describing: the listing lines are project-root-relative
    // -- the coordinate system read/write/edit resolve against -- so a line is
    // a literal read argument. The attribute stays AS TYPED (what the user
    // pointed at), so the two deliberately differ for a nested mention.
    out += std::string(kTreePathNote) + "\n";
    out += listing;
    if (!listing.empty() && listing.back() != '\n') out += '\n';
    out += "</file-tree>";
    return out;
}

}  // namespace

llm::Message ExpandMentions(std::string_view text, const std::filesystem::path& project_root,
                            const common::Logger& logger) {
    std::vector<llm::ContentBlock> blocks;
    blocks.push_back(llm::TextBlock{std::string(text)});

    int expanded = 0;
    int unresolved = 0;
    // Mentions tried and not expanded (unresolvable, or over the byte
    // budget): each costs filesystem calls, so a message of them is bounded
    // like one of expanded ones.
    int failed = 0;
    std::size_t expanded_bytes = 0;
    int over_budget = 0;   // left verbatim by the budget, not for being missing
    std::size_t search_from = 0;
    while (const auto token = NextToken(text, search_from)) {
        search_from = token->end;
        const std::string path_text(text.substr(token->begin + 1, token->end - token->begin - 1));

        if (expanded >= kMaxMentionsPerMessage || failed >= kMaxMentionsPerMessage ||
            expanded_bytes >= kMaxMentionBytesPerMessage) {
            ++unresolved;
            ++over_budget;
            continue;
        }

        const auto resolved = tools::confine(project_root, path_text, /*must_exist=*/true);
        if (!resolved.ok) {
            ++unresolved;
            ++failed;
            logger.debug("mention '@{}' could not be resolved: {}", path_text, resolved.error);
            continue;
        }
        // confine() merely CLASSIFIES an out-of-root path; the flag is advisory.
        // A mention must never inline material from outside the project: the
        // read tool would gate the same path, so the mention path gates here.
        if (resolved.outside_project_root) {
            ++unresolved;
            ++failed;
            logger.debug("mention '@{}' left verbatim: resolves outside the project root",
                         path_text);
            continue;
        }

        std::error_code ec;
        if (std::filesystem::is_directory(resolved.absolute_path, ec)) {
            // Listing lines carry the project-root-relative prefix so a line
            // pasted into read() works as-is; the attribute keeps the typed
            // form. Root mention -> "" (bare names already correct).
            std::string framed = FrameTree(
                path_text, resolved.absolute_path, project_root,
                tools::ProjectRelativePrefix(resolved, /*is_dir=*/true));
            if (expanded_bytes + framed.size() > kMaxMentionBytesPerMessage) {
                ++unresolved;
                ++failed;
                ++over_budget;
                continue;
            }
            expanded_bytes += framed.size();
            blocks.push_back(llm::TextBlock{std::move(framed)});
            ++expanded;
            continue;
        }
        // Regular files only. A FIFO or device node would block read_window's
        // open -- a mention must never wedge the session worker.
        if (!std::filesystem::is_regular_file(resolved.absolute_path, ec) || ec) {
            ++unresolved;
            ++failed;
            continue;
        }

        const auto window = tools::read_window(resolved.absolute_path, /*offset_1based=*/1,
                                               kMentionMaxLines, kMentionMaxLineLength);
        if (!window.ok || window.is_binary) {
            ++unresolved;
            ++failed;
            logger.debug("mention '@{}' left verbatim: {}", path_text,
                         window.is_binary ? "binary file" : window.error);
            continue;
        }
        std::string framed = FrameFile(path_text, window);
        if (expanded_bytes + framed.size() > kMaxMentionBytesPerMessage) {
            ++unresolved;
            ++failed;
            ++over_budget;
            continue;
        }
        expanded_bytes += framed.size();
        blocks.push_back(llm::TextBlock{std::move(framed)});
        ++expanded;
    }
    if (over_budget > 0) {
        blocks.push_back(llm::TextBlock{"[" + std::to_string(over_budget) + " @-mention(s)" +
                                        std::string(kBudgetNoteTail)});
    }

    if (expanded + unresolved > 0) {
        logger.info("expanded {} @-mention(s), {} left verbatim", expanded, unresolved);
    }
    return llm::Message{llm::Role::User, std::move(blocks)};
}

}  // namespace minimal::agent
