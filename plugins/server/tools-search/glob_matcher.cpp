#include "glob_matcher.hpp"


#include <cctype>
#include <filesystem>

#include "minimal/common/units.hpp"
#include "policy.hpp"

namespace minimal::tools_search {
namespace {

void EmitEscaped(std::string& out, char c) {
    // RE2 metacharacters that must be taken literally when they appear outside
    // the glob constructs handled by the scanner. `/` is never escaped -- rel
    // paths are POSIX throughout.
    switch (c) {
        case '.': case '+': case '(': case ')': case '^': case '$':
        case '|': case '\\': case '{': case '}':
        // `*?[]` normally never reach here -- TranslateBody consumes them as
        // glob constructs -- but the backslash-escape path routes a literal
        // one through, and a bare `*` in a regex is not a literal `*`.
        case '*': case '?': case '[': case ']':
            out += '\\';
            break;
        default:
            break;  // anything else is inert in RE2
    }
    out += c;
}

// Translates one brace-free stretch of pattern. `out` accumulates. Returns
// false on an unterminated `[`.
// The `]` ending a POSIX class (`[:alpha:]`) opening at glob[j] == '[', or
// npos when none opens there. git's wildmatch has them, and so does RE2. The
// name is letters only: a `[:` that starts no class is literal, and must not
// reach past the enclosing class's `]` for a `:]`.
std::size_t PosixClassEnd(std::string_view glob, std::size_t j) {
    if (glob[j] != '[' || j + 1 >= glob.size() || glob[j + 1] != ':') {
        return std::string_view::npos;
    }
    std::size_t end = j + 2;
    while (end < glob.size() && std::isalpha(static_cast<unsigned char>(glob[end])) != 0) ++end;
    if (end == j + 2 || end + 1 >= glob.size() || glob[end] != ':' || glob[end + 1] != ']') {
        return std::string_view::npos;
    }
    return end + 1;
}

// Returns the index of the `]` that terminates the class starting at
// glob[i] == '[', honoring POSIX first-position literals and backslash
// escapes; npos when unterminated. Shared by TranslateBody and the outer
// segment scanner -- the scanner must not split a segment at a backslash
// that lives INSIDE a class.
std::size_t FindClassClose(std::string_view glob, std::size_t i) {
    const std::size_t n = glob.size();
    std::size_t j = i + 1;
    if (j < n && glob[j] == ']') {
        j += 1;  // `[]...` -- literal first
    } else if (j + 1 < n && glob[j] == '!' && glob[j + 1] == ']') {
        j += 2;  // `[!]...` -- literal first after negation
    }
    for (; j < n; ++j) {
        if (glob[j] == '\\' && j + 1 < n) {
            ++j;
            continue;
        }
        // `[[:alpha:]]`: the class's `]` is the second, not the first.
        if (const std::size_t posix = PosixClassEnd(glob, j); posix != std::string_view::npos) {
            j = posix;
            continue;
        }
        if (glob[j] == ']') return j;
    }
    return std::string_view::npos;
}

// `at_start` / `at_end`: whether `glob` begins / ends the pattern (or a
// brace alternative). A stretch cut off by an escape or a brace is not: the
// `**` placements below are judged against the whole pattern, and `a\}**`
// made its `**` a whole pattern that crossed `/`.
bool TranslateBody(std::string_view glob, std::string& out, bool at_start, bool at_end) {
    const std::size_t n = glob.size();
    std::size_t i = 0;
    while (i < n) {
        const char c = glob[i];
        if (c == '*') {
            if (i + 1 < n && glob[i + 1] == '*') {
                // A bare `**` (the WHOLE pattern, no leading/trailing `/` to
                // anchor it into one of the three special placements below)
                // hit none of them and fell to the "collapses to a single
                // `*`" rule, so it matched only a single path segment
                // instead of the whole tree the way ripgrep and VS Code
                // treat it. Every real `**` placement pairs with a `/`; the
                // whole-pattern case is the one with none at all to pair.
                if (at_start && at_end && i == 0 && i + 2 == n) {
                    out += ".*";
                    i += 2;
                    continue;
                }
                // `**/` at the very start: zero or more leading directories.
                if (at_start && i == 0 && i + 2 < n && glob[i + 2] == '/') {
                    out += "(?:.*/)?";
                    i += 3;
                    continue;
                }
                // `/**` at the very end: everything beneath.
                if (at_end && i + 2 == n && i > 0 && glob[i - 1] == '/') {
                    out += ".*";
                    i += 2;
                    continue;
                }
                // `/**/` in the middle: the preceding `/` was already emitted.
                if (i + 2 < n && glob[i + 2] == '/' && i > 0 && glob[i - 1] == '/') {
                    out += "(?:.*/)?";
                    i += 3;
                    continue;
                }
                // Any other `**` collapses to a single `*` -- the git rule for
                // consecutive asterisks outside the three special placements.
                out += "[^/]*";
                i += 2;
                continue;
            }
            out += "[^/]*";
            i += 1;
            continue;
        }
        if (c == '?') {
            out += "[^/]";
            i += 1;
            continue;
        }
        if (c == '[') {
            // POSIX rules: a `]` in FIRST position (or right after a `!`
            // negation) is a literal member, not the terminator. A backslash
            // escapes the next character anywhere in the class: `\]` is a
            // literal member, not the terminator.
            const std::size_t close = FindClassClose(glob, i);
            if (close == std::string_view::npos) return false;
            out += '[';
            std::size_t body = i + 1;
            if (glob[body] == '!') {  // negate: `!` is glob, `^` is RE2
                // Never across a separator, as `?` and `*` never are:
                // `a[!x]c` must not match `a/c`.
                out += "^/";
                body += 1;
            }
            // Translated, not copied: in a glob `[\d]` is the letter d, and
            // copied into RE2 it was every digit; a leading `^` is a member,
            // not RE2's negation.
            for (std::size_t k = body; k < close; ++k) {
                const char member = glob[k];
                if (const std::size_t posix = PosixClassEnd(glob, k);
                    posix != std::string_view::npos && posix < close) {
                    out.append(glob.substr(k, posix + 1 - k));  // RE2 reads it as is
                    k = posix;
                } else if (member == '\\' && k + 1 < close) {
                    const char literal = glob[++k];
                    if (std::isalnum(static_cast<unsigned char>(literal)) == 0) out += '\\';
                    out += literal;
                } else if (member == '\\' || member == '[' ||
                           (k == body && (member == '^' || member == ']')) ||
                           // An edge `-` is a member; after the `/` a
                           // negation emits, it would start a range.
                           (member == '-' && (k == body || k + 1 == close))) {
                    out += '\\';
                    out += member;
                } else {
                    out += member;
                }
            }
            out += ']';
            i = close + 1;
            continue;
        }
        EmitEscaped(out, c);
        i += 1;
    }
    return true;
}

// Depth-aware scan for the `}` matching the `{` at `open`. npos = unbalanced.
std::size_t MatchingBrace(std::string_view glob, std::size_t open) {
    int depth = 0;
    for (std::size_t i = open; i < glob.size(); ++i) {
        if (glob[i] == '\\') {
            i += 1;  // escaped char, skip -- keeps `\{` from opening a group
            continue;
        }
        // A class is one member whatever it holds: `{a,[}]}` closes at the
        // last brace, not the one inside the class.
        if (glob[i] == '[') {
            const std::size_t close = FindClassClose(glob, i);
            if (close != std::string_view::npos) {
                i = close;
                continue;
            }
        }
        if (glob[i] == '{') depth += 1;
        if (glob[i] == '}') {
            depth -= 1;
            if (depth == 0) return i;
        }
    }
    return std::string_view::npos;
}

}  // namespace

namespace {

// The translator's caps. RE2's linear-time guarantee -- the reason the
// dependency exists -- is moot if the TRANSLATION blows up first: nested brace
// alternation duplicated each level into the output (`{{a,b},{a,b}}` doubles),
// so a ~320-byte model-authored pattern reached a 2^40-byte string before RE2
// ever saw it, and the recursion depth was stack-bound. Past kMaxBraceDepth or
// kMaxTranslatedBytes the pattern is refused (nullopt -> the tool's error
// result), not matched.

bool GlobToRegexImpl(std::string_view glob, GlobFlags flags, int depth, std::string& out) {
    if (depth > kMaxBraceDepth) return false;
    const std::size_t n = glob.size();
    std::size_t i = 0;
    while (i < n) {
        if (glob[i] == '{' && HasFlag(flags, GlobFlags::kBraceAlternation)) {
            const std::size_t close = MatchingBrace(glob, i);
            if (close == std::string_view::npos) return false;
            // Split top-level commas of the brace body, translating each
            // alternative recursively (nested braces are allowed) INTO `out`
            // -- the old shape translated each alternative to its OWN string
            // and appended, which is where the doubling hid.
            const std::string_view body = glob.substr(i + 1, close - i - 1);
            out += "(?:";
            int brace_depth = 0;
            std::size_t start = 0;
            bool first_alternative = true;
            for (std::size_t j = 0; j <= body.size(); ++j) {
                const bool at_end = j == body.size();
                if (!at_end) {
                    if (body[j] == '\\') {
                        j += 1;  // keep escapes inside one alternative
                        continue;
                    }
                    if (body[j] == '[') {  // a comma in a class splits nothing
                        const std::size_t close = FindClassClose(body, j);
                        if (close != std::string_view::npos) {
                            j = close;
                            continue;
                        }
                    }
                    if (body[j] == '{') brace_depth += 1;
                    if (body[j] == '}') brace_depth -= 1;
                    if (body[j] != ',' || brace_depth > 0) continue;
                }
                if (!first_alternative) out += '|';
                first_alternative = false;
                if (!GlobToRegexImpl(body.substr(start, j - start), flags, depth + 1, out)) {
                    return false;
                }
                start = j + 1;
            }
            out += ')';
            i = close + 1;
            continue;
        }
        if (glob[i] == '}' && HasFlag(flags, GlobFlags::kBraceAlternation)) {
            return false;  // an unmatched `}` inside brace mode is a
                           // typo, not a literal -- fail the pattern
        }
        if (glob[i] == '\\') {
            // Backslash escape: take the next character literally.
            if (i + 1 >= n) return false;
            EmitEscaped(out, glob[i + 1]);
            i += 2;
            continue;
        }
        const std::size_t seg_start = i;
        while (i < n && glob[i] != '{' && glob[i] != '}' && glob[i] != '\\') {
            if (glob[i] == '[') {
                // A character class is consumed WHOLE, escapes included: the
                // old scanner broke at any backslash, so a class containing
                // `\]` was split and the pattern failed outright. An
                // unterminated class stays a failed pattern (the gitignore
                // rule "unterminated constructs fail"), never a literal.
                const std::size_t close = FindClassClose(glob, i);
                if (close == std::string_view::npos) return false;
                i = close + 1;
                continue;
            }
            i += 1;
        }
        if (i == seg_start) {
            // A brace metacharacter in literal mode (gitignore): the segment
            // scanner stopped without advancing, so consume it here or the
            // outer loop spins forever.
            EmitEscaped(out, glob[i]);
            i += 1;
            continue;
        }
        if (!TranslateBody(glob.substr(seg_start, i - seg_start), out, seg_start == 0, i == n)) {
            return false;
        }
        if (out.size() > kMaxTranslatedBytes) return false;
    }
    return out.size() <= kMaxTranslatedBytes;
}

}  // namespace

std::optional<std::string> GlobToRegex(std::string_view glob, GlobFlags flags) {
    // A pattern longer than its translation may be is refused before any of
    // it is translated: a segment is translated whole before the cap is
    // checked, so an oversized one would be allocated first (`*` grows
    // five-fold).
    if (glob.size() > kMaxTranslatedBytes) return std::nullopt;
    std::string out;
    out.reserve(glob.size() * 2);
    if (!GlobToRegexImpl(glob, flags, 0, out)) return std::nullopt;
    return out;
}

std::optional<std::string> WalkRelativeGlobProblem(std::string_view glob) {
    const std::filesystem::path path(glob);
    if (path.is_absolute()) return "must be relative to the search root";
    for (const auto& component : path) {
        if (component == "..") return "must not traverse out of the search root";
    }
    return std::nullopt;
}

bool IsLiteralGlob(std::string_view glob) {
    return glob.find_first_of("*?[]{\\") == std::string_view::npos;
}

}  // namespace minimal::tools_search
