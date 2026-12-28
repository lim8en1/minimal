#include "command_scanner.hpp"
#include "policy.hpp"
#include "reader_operands.hpp"

#include <tree_sitter/api.h>
#include <tree_sitter/parser.h>  // the vendored grammar's tree_sitter_bash()

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>
#include <string>
#include <utility>

extern "C" const TSLanguage* tree_sitter_bash(void);

namespace minimal::tools_bash {
namespace {

// Builtins that execute text in the current shell, so the program they run is
// not a literal anywhere in the string. Listing them is not an interpreter
// denylist: `bash -c '...'` keeps `bash` as its program, which resolves to a
// path and is therefore grantable, whereas these have no program at all.
bool RunsUnnamedCode(std::string_view word) {
    return word == "eval" || word == "." || word == "source" || word == "exec";
}

// Shell reserved words that THIS GRAMMAR leaves unstructured: `time` and
// `coproc` parse as a plain command_name with the real program demoted to an
// argument. The rest of the reserved set never appears as a command_name in a
// well-formed tree -- the grammar models `if`/`while`/`case`/... as their own
// node types -- so listing them here only matters for misplaced keywords,
// where there is no real program to lose. The whole set is kept (rather than
// just time/coproc) so the answer does not depend on the grammar's coverage
// of each keyword staying silently the same.
bool IsReservedWord(std::string_view word) {
    static constexpr std::string_view kReserved[] = {
        "!",    "[[",       "]]", "case",   "coproc", "do",   "done",
        "elif", "else",     "esac", "fi",   "for",    "function",
        "if",   "in",       "select", "then", "time", "until", "while",
    };
    return std::find(std::begin(kReserved), std::end(kReserved), word) != std::end(kReserved);
}

// `command`/`builtin` are ordinary builtins, not shell reserved words, so the
// grammar records them as an ordinary literal command_name -- but like
// `time`/`coproc` they run their own next argument as a program rather than
// being a program themselves. Handled alongside IsReservedWord below.
bool IsProgramWrapper(std::string_view word) {
    return word == "command" || word == "builtin";
}

// `NAME=value` as the shell reads it in front of a program: an identifier,
// then `=`.
bool IsAssignmentWord(std::string_view word) {
    const auto eq = word.find('=');
    if (eq == std::string_view::npos || eq == 0) return false;
    if (std::isdigit(static_cast<unsigned char>(word.front())) != 0) return false;
    return std::all_of(word.begin(), word.begin() + static_cast<std::ptrdiff_t>(eq), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

struct ParserDeleter {
    void operator()(TSParser* p) const { ts_parser_delete(p); }
};
struct TreeDeleter {
    void operator()(TSTree* t) const { ts_tree_delete(t); }
};

void Record(ScanResult& out, std::string word) {
    if (word.empty()) return;
    if (std::find(out.command_words.begin(), out.command_words.end(), word) ==
        out.command_words.end()) {
        out.command_words.push_back(std::move(word));
    }
}

std::string_view NodeText(TSNode node, std::string_view src) {
    const auto start = ts_node_start_byte(node);
    return src.substr(start, ts_node_end_byte(node) - start);
}

std::string_view Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

// A redirect that WRITES, vs one inert to a file-permission model. The
// operator is an ANONYMOUS child of file_redirect, so it is invisible to
// named-child iteration: `2>&1`/`>&-` name only file descriptors; `< f` is
// input-only; `2>/dev/null` names the one file nobody wants a rule about.
// Everything else -- `> f`, `>> f`, `&> f`, `2> f` -- is treated as a write.
// An expansion target or unknown shape is a write too: this is best-effort
// classification feeding the safe direction.
// One redirect's write, if it writes a file: its target when the target is a
// literal path (nullopt when it is computed, expanded or unreadable).
struct RedirectWrite {
    std::optional<std::string> target;
};

// The literal text of a redirect destination, quotes removed, or nullopt when
// the shell would compute it: an expansion or substitution, a glob, a brace
// expansion, a tilde, a backslash escape -- anything whose final path this
// scan cannot know.
std::optional<std::string> LiteralTarget(TSNode node, std::string_view src) {
    const std::string type = ts_node_type(node);
    const std::string_view text = NodeText(node, src);
    if (type == "word") {
        if (text.empty() || text.front() == '~' ||
            text.find_first_of("$`*?[{\\") != std::string_view::npos) {
            return std::nullopt;
        }
        return std::string(text);
    }
    if (type == "raw_string" && text.size() >= 2) {
        return std::string(text.substr(1, text.size() - 2));
    }
    if (type == "string" && text.size() >= 2) {
        // Double quotes: literal only when nothing inside expands or escapes.
        for (std::uint32_t i = 0; i < ts_node_named_child_count(node); ++i) {
            if (std::string_view(ts_node_type(ts_node_named_child(node, i))) != "string_content") {
                return std::nullopt;
            }
        }
        const std::string_view inner = text.substr(1, text.size() - 2);
        if (inner.find_first_of("$`\\") != std::string_view::npos) return std::nullopt;
        return std::string(inner);
    }
    return std::nullopt;
}

std::optional<RedirectWrite> RedirectWrites(TSNode redirect, std::string_view src) {
    // A redirect the grammar could not read is a write to an unknown place.
    // `1<>file` opens file for writing, but parses as `1<` with the `>` in
    // an ERROR: read by its operator, it looked like an input.
    if (ts_node_has_error(redirect)) return RedirectWrite{};
    const std::uint32_t all = ts_node_child_count(redirect);
    // The operator is the redirect's one anonymous child, so it is found
    // over ALL children.
    std::optional<std::string_view> output_op;
    std::uint32_t op_end = 0;
    for (std::uint32_t i = 0; i < all; ++i) {
        const TSNode child = ts_node_child(redirect, i);
        if (ts_node_is_named(child)) continue;
        output_op = NodeText(child, src);
        op_end = ts_node_end_byte(child);
        break;
    }
    // No operator at all is a tree this scan does not understand: a write.
    if (!output_op) return RedirectWrite{};
    // Input (`<`, `<&`; RedirectReadsFile judges those) writes nothing.
    if (*output_op == "<" || *output_op == "<&") return std::nullopt;
    // fd-close (`>&-`, `<&-`) writes nothing -- unless a word is glued to it.
    // The grammar takes `>&-file` as the close plus a destination; bash then
    // passes `file` as an argument, but zsh opens `-file` for writing (its
    // `>&word`). The shell is the operator's choice, so a glued word is a
    // write to a place this scan cannot name. Spaced (`>&- foo`) it is an
    // argument in every shell.
    if (*output_op == ">&-" || *output_op == "<&-") {
        const std::uint32_t n = ts_node_named_child_count(redirect);
        for (std::uint32_t i = 0; i < n; ++i) {
            const TSNode child = ts_node_named_child(redirect, i);
            if (std::string_view(ts_node_type(child)) == "file_descriptor") continue;
            if (ts_node_start_byte(child) == op_end) return RedirectWrite{};
        }
        return std::nullopt;
    }
    // Any operator not known to write a named file is a write to a place
    // this scan cannot name: failing closed is the only answer that stays
    // right as the grammar grows.
    if (*output_op != ">" && *output_op != ">>" && *output_op != "&>" && *output_op != "&>>" &&
        *output_op != ">|" && *output_op != ">&") {
        return RedirectWrite{};
    }
    // Output operator: inert when the destination is /dev/null, OR the
    // operator is the ambiguous `>&` AND the destination is pure digits --
    // bash reads `>&1` as a duplication (the same target `2>&1` names), never
    // a filename, but `>&word`/`>&file` writes exactly like `&>` does. The
    // destination is the next named child after the operator (word/
    // expansion); the leading file_descriptor field (`2>...`) is skipped.
    const std::uint32_t n = ts_node_named_child_count(redirect);
    for (std::uint32_t i = 0; i < n; ++i) {
        const TSNode child = ts_node_named_child(redirect, i);
        const std::string type = ts_node_type(child);
        if (type == "file_descriptor") continue;
        const std::string_view text = NodeText(child, src);
        if (*output_op == ">&" && !text.empty() &&
            text.find_first_not_of("0123456789") == std::string_view::npos) {
            return std::nullopt;  // >&N: fd duplication, not a write
        }
        if (type == "word" && text == "/dev/null") return std::nullopt;
        return RedirectWrite{LiteralTarget(child, src)};  // a real file, or unreadable
    }
    return RedirectWrite{};  // operator with no recognizable destination: assume a write
}

// One input redirect's read, if it reads a file: its target when the target
// is a literal path (nullopt when it is computed or unreadable).
struct RedirectRead {
    std::optional<std::string> target;
};

// An input redirect that opens a file (`< f`, `<f`): the shell reads it on
// the command's behalf, and no stage names it -- `head < .env` stages as a
// bare `head`, and the file is judged as a read. `<&N` duplicates a
// descriptor and `< /dev/null` reads nothing; anything else, computed
// targets included, is a read.
std::optional<RedirectRead> RedirectReads(TSNode redirect, std::string_view src) {
    std::optional<std::string_view> input_op;
    const std::uint32_t all = ts_node_child_count(redirect);
    for (std::uint32_t i = 0; i < all; ++i) {
        const TSNode child = ts_node_child(redirect, i);
        if (ts_node_is_named(child)) continue;
        const std::string_view op = NodeText(child, src);
        if (op == "<" || op == "<&") {
            input_op = op;
            break;
        }
    }
    if (!input_op) return std::nullopt;
    const std::uint32_t n = ts_node_named_child_count(redirect);
    for (std::uint32_t i = 0; i < n; ++i) {
        const TSNode child = ts_node_named_child(redirect, i);
        const std::string type = ts_node_type(child);
        if (type == "file_descriptor") continue;
        const std::string_view text = NodeText(child, src);
        if (*input_op == "<&" && !text.empty() &&
            text.find_first_not_of("0123456789") == std::string_view::npos) {
            return std::nullopt;  // <&N: fd duplication
        }
        if (type == "word" && text == "/dev/null") return std::nullopt;
        return RedirectRead{*input_op == "<" ? LiteralTarget(child, src) : std::nullopt};
    }
    return RedirectRead{};
}

// Where an inert redirect (one that neither writes nor reads a file: `2>
// /dev/null`, `2>&1`, `>&-`, `< /dev/null`) ends: past its destination, or
// past its operator when it takes none. Words after that are the command's
// arguments (`> /dev/null -rf /`), not the redirect's.
std::uint32_t InertRedirectEnd(TSNode redirect, std::string_view src) {
    std::uint32_t end = ts_node_start_byte(redirect);
    bool closes = false;
    const std::uint32_t all = ts_node_child_count(redirect);
    for (std::uint32_t i = 0; i < all; ++i) {
        const TSNode child = ts_node_child(redirect, i);
        if (ts_node_is_named(child)) continue;
        const std::string_view op = NodeText(child, src);
        closes = op == ">&-" || op == "<&-";
        end = ts_node_end_byte(child);
        break;
    }
    if (closes) return end;
    const std::uint32_t n = ts_node_named_child_count(redirect);
    for (std::uint32_t i = 0; i < n; ++i) {
        const TSNode child = ts_node_named_child(redirect, i);
        if (std::string_view(ts_node_type(child)) == "file_descriptor") continue;
        return std::max(end, ts_node_end_byte(child));
    }
    return end;
}

// A word's or concatenation's spelling with every quoted or expanded part
// standing in as one plain character: what brace expansion sees. The
// grammar splits `{a,b}` into a concatenation of words around the braces.
std::string UnquotedText(TSNode node, std::string_view src) {
    if (std::string_view(ts_node_type(node)) == "word") return std::string(NodeText(node, src));
    std::string out;
    const std::uint32_t all = ts_node_child_count(node);
    for (std::uint32_t i = 0; i < all; ++i) {
        const TSNode child = ts_node_child(node, i);
        if (ts_node_is_named(child) && std::string_view(ts_node_type(child)) != "word") {
            out += '_';
        } else {
            out.append(NodeText(child, src));
        }
    }
    return out;
}

// Whether an unquoted word is one the shell brace-expands into several
// (`{a,b}`, `x{,.bak}`, `{1..3}`): a `{` with a `,` or `..` before its
// matching `}`. Escaped braces are literal. Over-matching only keeps an
// allow from vouching, so a near miss errs the safe way.
bool BraceExpands(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\') {
            ++i;
            continue;
        }
        if (text[i] != '{') continue;
        int depth = 0;
        for (std::size_t j = i; j < text.size(); ++j) {
            const char c = text[j];
            if (c == '\\') {
                ++j;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}') {
                if (--depth == 0) break;
            } else if (depth == 1 &&
                       (c == ',' || (c == '.' && j + 1 < text.size() && text[j + 1] == '.'))) {
                return true;
            }
        }
    }
    return false;
}

// The node kinds a command_name (or one of its children) may be built from
// while still spelling a literal program. Anything else -- simple_expansion,
// command_substitution, variable_name, ... -- means the program is computed,
// not named. An allow-list, because the grammar invents new node kinds
// faster than any deny-list would be updated.
bool IsLiteralKind(std::string_view type) {
    return type == "word" || type == "string" || type == "raw_string" ||
           type == "ansi_c_string" || type == "string_content" ||
           type == "concatenation" || type == "number";
}

// A "word" node is bash's UNQUOTED literal: outside quotes, a backslash
// escapes the next character, a leading `~` triggers tilde expansion, and
// `* ? [ {` are glob/brace metacharacters -- the shell resolves all of these
// to something other than the node's own spelling before exec ever sees it.
// `\rm`, `~/bin/deploy` and `/usr/bin/r?` all parse as a single "word" node
// with that literal text, so recording the text verbatim would record a
// string nothing on disk answers to while the program that actually runs
// (rm, the file `~/bin/deploy` expands to, whatever matches `r?`) goes
// unnamed -- the exact invariant violation this file's header warns about.
// Rejecting these as non-plain is conservative, not a decode attempt: it can
// only make the scanner ask more, never grant more.
bool IsPlainWord(std::string_view text) {
    if (text.empty()) return true;
    if (text.front() == '~') return false;
    return text.find_first_of("\\*?[{") == std::string_view::npos;
}

// True iff `node`'s subtree is entirely literal kinds; the dequoted text of
// the program it spells is appended to `out_text` either way (ignored by the
// caller when this returns false). Depth-capped: a literal is bounded by the
// nesting inside ONE command_name (concatenation/string structure), which is
// small; the cap turns a pathological input into "computed, not named" --
// complete = false -- instead of unbounded recursion.
bool CollectLiteral(TSNode node, std::string_view src, std::string& out_text, int depth = 0) {
    if (depth > kMaxLiteralDepth) return false;
    const std::string type = ts_node_type(node);
    if (!IsLiteralKind(type)) return false;

    const std::uint32_t n = ts_node_named_child_count(node);
    if (n == 0) {
        // A leaf literal. Quoted kinds strip their quotes: `$'rm'` must name
        // rm, or a program spelled in quotes could never be granted.
        const std::string_view text = NodeText(node, src);
        if (type == "string" || type == "raw_string") {
            // Single/double quotes: bash does not tilde-expand or glob a
            // quoted spelling, and a single-quoted backslash is literal. A
            // double-quoted one may still escape (string_content, below).
            if (type == "string" && text.find('\\') != std::string_view::npos) return false;
            if (text.size() >= 2) out_text.append(text.substr(1, text.size() - 2));
        } else if (type == "ansi_c_string") {
            // $'...': backslash IS a live escape here. An undecoded sequence
            // ($'\x72m') would misname the program as the literal text
            // "\x72m" instead of failing closed on the real one ("rm").
            // Decoding every C escape is out of scope; refusing is safe.
            if (text.size() < 3) return true;  // malformed -- nothing to decode
            const std::string_view inner = text.substr(2, text.size() - 3);
            if (inner.find('\\') != std::string_view::npos) return false;
            out_text.append(inner);
        } else if (type == "word") {
            if (!IsPlainWord(text)) return false;
            out_text.append(text);
        } else if (type == "string_content") {
            // Inside double quotes a backslash still escapes `$`, `` ` ``,
            // `"`, `\` and a newline (`"r\<newline>m"` runs rm), so the text
            // as written is not what exec sees. Refused, like $'...' above.
            if (text.find('\\') != std::string_view::npos) return false;
            out_text.append(text);
        } else {
            out_text.append(text);
        }
        return true;
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!CollectLiteral(ts_node_named_child(node, i), src, out_text, depth + 1)) {
            return false;
        }
    }
    return true;
}

// One argument word as a reader program receives it (reader_operands.hpp).
ReaderArg ArgOf(TSNode node, std::string_view src) {
    std::string text;
    if (CollectLiteral(node, src, text)) return {std::move(text), ReaderArg::Kind::kLiteral};
    const std::string type = ts_node_type(node);
    const std::string_view raw = NodeText(node, src);
    // An unquoted word CollectLiteral refused for its escapes, braces or
    // wildcards (it guards program names, which none of them may hide):
    // as an argument, `\;` is `;`, `{}` is `{}` (no comma, no range), and
    // a wildcard makes it a glob.
    // (The grammar reads `{}` as a concatenation of brace tokens.)
    if ((type == "word" || type == "concatenation") && !raw.empty() && raw.front() != '~' &&
        raw.find_first_of("$`'\"") == std::string_view::npos && !BraceExpands(raw)) {
        std::string decoded;
        bool glob = false;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                decoded += raw[++i];
                continue;
            }
            glob = glob || raw[i] == '*' || raw[i] == '?' || raw[i] == '[';
            decoded += raw[i];
        }
        if (!glob) return {std::move(decoded), ReaderArg::Kind::kLiteral};
        if (raw.find('\\') == std::string_view::npos) {
            return {std::string(raw), ReaderArg::Kind::kGlob};
        }
        return {std::string(raw), ReaderArg::Kind::kComputed};
    }
    // Double quotes keep an expansion one word; so does a lone tilde path.
    if (type == "string" ||
        (type == "word" && !raw.empty() && raw.front() == '~' &&
         raw.find_first_of("$`{*?[\\") == std::string_view::npos)) {
        return {std::string(raw), ReaderArg::Kind::kOneWord};
    }
    return {std::string(raw), ReaderArg::Kind::kComputed};
}

// The directory a glob operand reads from, when the glob cannot leave it:
// wildcards in the last component only, one that does not start with `.`
// or `[` (so it matches no dotfile, the dotenv files among them), and no
// `..`, `~` or absolute start. nullopt otherwise: its reads are unknown.
std::optional<std::string> GlobReadDir(std::string_view glob) {
    if (glob.empty() || glob.front() == '/' || glob.front() == '~' ||
        glob.find("..") != std::string_view::npos) {
        return std::nullopt;
    }
    const auto slash = glob.find_last_of('/');
    const std::string_view dir = slash == std::string_view::npos ? "." : glob.substr(0, slash);
    const std::string_view last = slash == std::string_view::npos ? glob : glob.substr(slash + 1);
    if (dir.find_first_of("*?[") != std::string_view::npos) return std::nullopt;
    if (last.empty() || last.front() == '.' || last.front() == '[') return std::nullopt;
    return std::string(dir.empty() ? "/" : dir);
}

// Programs whose job is to run their argument as a program, and the flags
// of each that take a separate value. nullopt: `program` is not one;
// npos: the program it runs cannot be told (a computed word where a flag
// or the program would be).
std::optional<std::size_t> WrappedProgram(std::string_view program,
                                          const std::vector<ReaderArg>& args) {
    struct Wrapper {
        std::string_view name;
        std::vector<std::string_view> value_flags;
        int leading_args;  // positional words before the program (timeout's duration)
    };
    static const std::vector<Wrapper> kWrappers = {
        {"command", {}, 0},
        {"builtin", {}, 0},
        {"exec", {"-a"}, 0},
        {"nohup", {}, 0},
        {"time", {"-f", "-o"}, 0},
        {"env", {"-u", "-C", "-S"}, 0},
        {"nice", {"-n"}, 0},
        {"timeout", {"-s", "-k"}, 1},
        {"stdbuf", {"-i", "-o", "-e"}, 0},
        {"ionice", {"-c", "-n", "-p"}, 0},
        {"sudo", {"-u", "-g", "-h", "-p", "-C", "-D", "-r", "-t"}, 0},
        {"doas", {"-u", "-C"}, 0},
        {"xargs", {"-I", "-n", "-P", "-L", "-d", "-s", "-E", "-a"}, 0},
    };
    const auto wrapper = std::find_if(kWrappers.begin(), kWrappers.end(),
                                      [&](const Wrapper& w) { return w.name == program; });
    if (wrapper == kWrappers.end()) return std::nullopt;
    int leading = wrapper->leading_args;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const ReaderArg& arg = args[i];
        if (arg.kind != ReaderArg::Kind::kLiteral) return std::string::npos;
        if (arg.text == "--") return i + 1 < args.size() ? i + 1 : std::string::npos;
        if (arg.text.size() > 1 && arg.text[0] == '-') {
            // `command -v x` looks x up; it runs nothing.
            if (program == "command" && arg.text.find_first_of("vV") != std::string::npos) {
                return args.size();
            }
            if (std::find(wrapper->value_flags.begin(), wrapper->value_flags.end(), arg.text) !=
                wrapper->value_flags.end()) {
                ++i;
            }
            continue;
        }
        if (program == "env" && arg.text.find('=') != std::string::npos) continue;
        if (leading > 0) {
            --leading;
            continue;
        }
        return i;
    }
    return std::string::npos;
}

std::string BasenameOf(const std::string& word) {
    const auto slash = word.find_last_of('/');
    return slash == std::string::npos || slash + 1 == word.size() ? word : word.substr(slash + 1);
}

class Walker {
public:
    Walker(std::string_view src, ScanResult& out) : src_(src), out_(out) {}

    // An explicit-stack traversal, not recursion. tree-sitter-bash builds
    // LEFT-DEEP trees for operator chains (`a && b && c && ...`): depth is
    // linear in the term count, so a long command string -- one tool call, the
    // model's to write -- overflowed the session worker's stack. The overflow
    // is a SIGSEGV, uncatchable by the executor's Run guard; iteration makes
    // the failure mode unreachable rather than bounded (the RE2 lesson).
    void Run(TSNode root) {
        std::vector<TSNode> stack{root};
        while (!stack.empty()) {
            const TSNode node = stack.back();
            stack.pop_back();
            const std::string type = ts_node_type(node);
            const std::uint32_t n = ts_node_named_child_count(node);
            if (type == "redirected_statement") AttributeStrayWords(node);
            if (type == "command") RecordStage(node);
            if (type == "declaration_command" || type == "unset_command") {
                RecordStateStage(node);
            } else if (type == "variable_assignment" || type == "variable_assignments") {
                // A command's own env prefix is part of that command's stage;
                // a declaration's assignments are part of the declaration.
                // The counter of `for ((i=0; ...))` is arithmetic, not a
                // statement.
                const std::string_view parent = ts_node_type(ts_node_parent(node));
                if (parent != "command" && parent != "declaration_command" &&
                    parent != "variable_assignments" && !InArithmeticForHeader(node)) {
                    RecordStateStage(node);
                }
            }
            if (type == "file_redirect") {
                if (const auto write = RedirectWrites(node, src_)) {
                    out_.allow_eligible = false;
                    out_.writes_files = true;
                    if (write->target) {
                        out_.write_targets.push_back(*write->target);
                    } else {
                        out_.write_targets_known = false;
                    }
                } else if (const auto read = RedirectReads(node, src_)) {
                    if (read->target) {
                        out_.read_targets.push_back(*read->target);
                    } else {
                        out_.read_targets_known = false;
                    }
                } else {
                    inert_.emplace_back(ts_node_start_byte(node), InertRedirectEnd(node, src_));
                }
            }
            if (((type == "word" || type == "concatenation") &&
                 BraceExpands(UnquotedText(node, src_))) ||
                type == "brace_expression") {
                out_.allow_eligible = false;
                out_.expands_braces = true;
            }
            if (type == "command_name") {
                if (HandleCommandName(node)) continue;
                // The program is computed, not named ($X args, foo$(nproc)
                // bar) -- nothing meaningful to grant. The subtree may still
                // contain command_substitutions whose commands ARE literal,
                // so keep walking: `echo `id`` names id even where the
                // program slot is dynamic. The descent shares THIS stack --
                // calling Run recursively here would put one C++ frame back
                // per substitution-nesting level, the same overflow the
                // iterative walk exists to make unreachable.
                out_.complete = false;
            }
            // Pushed in reverse so children are VISITED in order: disclosure
            // order is the command's order, and tests assert on it.
            for (std::uint32_t i = n; i-- > 0;) stack.push_back(ts_node_named_child(node, i));
        }
    }

    // One stage per `command` node, wherever the grammar puts one -- top level,
    // pipeline stage, subshell, do-group, command substitution. Stage text is
    // the node's words: its redirects cut out, a reserved word in the command
    // slot (`time`, `coproc`) dropped the same way command_words demotes it,
    // and its env prefix kept (see ScanResult::stages for why; the stage
    // without the prefix goes to unprefixed_stages, for ask/deny only).
    // Substitution stages included: the allow conjunction must cover EVERY
    // program the parse names, which is exactly the grant model.
    void RecordStage(TSNode node) {
        const std::uint32_t n = ts_node_named_child_count(node);
        std::vector<Piece> pieces;
        bool cut = true;  // nothing before the first piece to join to
        bool any_word = false;
        for (std::uint32_t i = 0; i < n; ++i) {
            const TSNode child = ts_node_named_child(node, i);
            const std::string_view type = ts_node_type(child);
            if (IsRedirect(type)) {
                AppendStrayWords(child, pieces);
                cut = true;
                continue;
            }
            const bool prefix = !any_word && type == "variable_assignment";
            any_word = any_word || !prefix;
            pieces.push_back({child, !cut, prefix});
            cut = false;
        }
        // The stray words of a redirect after the command (Run, below).
        for (auto& [id, words] : stray_) {
            if (id != node.id) continue;
            if (!words.empty()) words.front().raw_join = false;
            pieces.insert(pieces.end(), words.begin(), words.end());
        }
        const auto program = std::find_if(pieces.begin(), pieces.end(),
                                          [](const Piece& piece) { return !piece.prefix; });
        if (program != pieces.end() &&
            std::string_view(ts_node_type(program->node)) == "command_name") {
            // A quoted spelling ('time' make) is NOT the reserved word -- trim
            // before comparing, or a quoted program name would be demoted.
            const std::string_view name = Trim(NodeText(program->node, src_));
            if (name.find_first_of("'\"") == std::string_view::npos && IsReservedWord(name)) {
                // `time`/`coproc`: not the program.
                auto next = pieces.erase(program);
                if (next != pieces.end()) next->raw_join = false;
                // The grammar reads `time FOO=1 sudo x` as arguments of
                // `time`, but the shell gives FOO=1 to sudo as an env prefix:
                // marked as one, so the stage keeps it and a deny on `sudo *`
                // still sees the program word.
                for (; next != pieces.end() && IsAssignmentWord(NodeText(next->node, src_)); ++next) {
                    next->prefix = true;
                }
            }
        }
        // The stage is the WHOLE remainder of the command node -- program and
        // arguments -- not just the program word: "git status" must come out
        // of `git status -C x`, or argument-bearing rules could never match.
        const std::string bare = JoinPieces(pieces, /*with_prefix=*/false);
        if (bare.empty()) return;  // bare assignments: no stage to speak of
        const bool prefixed = pieces.front().prefix;
        AddUnique(out_.stages, prefixed ? JoinPieces(pieces, true) : bare);
        if (prefixed) AddUnique(out_.unprefixed_stages, bare);
        AnalyzeProgram(node, pieces, prefixed, bare);
    }


    // A statement that changes the shell's variables (`export X=y`, `X=y`,
    // `unset X`): a stage of its own, whole, so an allow list that does not
    // name it keeps the command from running unprompted. An exported value
    // reaches every later program -- in this call and, through the persisted
    // session env, in later calls too.
    void RecordStateStage(TSNode node) {
        const std::string text(Trim(NodeText(node, src_)));
        if (!text.empty()) AddUnique(out_.stages, text);
    }

private:
    // One word of a stage: a named child of the command (or of one of its
    // redirects), and whether it follows the previous piece with nothing cut
    // out between them -- then the text between them is kept as written.
    struct Piece {
        TSNode node;
        bool raw_join;
        bool prefix;  // a leading variable_assignment
    };

    // What a stage's program does with its words, where this scan knows the
    // program: a cd's target (the directory later relative paths are read
    // from), and a reader's files (reader_operands.hpp) -- read, written,
    // or the commands it runs.
    void AnalyzeProgram(TSNode command, const std::vector<Piece>& pieces, bool prefixed,
                        const std::string& bare) {
        const auto program = std::find_if(pieces.begin(), pieces.end(),
                                          [](const Piece& piece) { return !piece.prefix; });
        if (program == pieces.end()) return;
        std::vector<ReaderArg> words;
        words.push_back(ArgOf(program->node, src_));
        if (std::string_view(ts_node_type(program->node)) == "command_name") {
            std::string name;
            bool literal = true;
            const std::uint32_t n = ts_node_named_child_count(program->node);
            for (std::uint32_t i = 0; i < n && literal; ++i) {
                literal = CollectLiteral(ts_node_named_child(program->node, i), src_, name);
            }
            words.front() = literal ? ReaderArg{name, ReaderArg::Kind::kLiteral}
                                    : ReaderArg{name, ReaderArg::Kind::kComputed};
        }
        for (auto it = program + 1; it != pieces.end(); ++it) words.push_back(ArgOf(it->node, src_));
        const Analysis analysis = AnalyzeWords(words, /*depth=*/0, /*operands_from_stdin=*/false);
        // A filter on a pipe -- reading only what the stage before it writes
        // -- needs no allow of its own.
        if (!prefixed && analysis.pure_filter) {
            const TSNode parent = ts_node_parent(command);
            if (std::string_view(ts_node_type(parent)) == "pipeline" &&
                ts_node_named_child(parent, 0).id != command.id) {
                AddUnique(out_.filter_stages, bare);
            }
        }
    }

    struct Analysis {
        bool pure_filter = false;    // a known filter reading only its stdin
        bool reads_found_files = false;  // a reader handed find's `{}`
    };

    // `words`: a program and its arguments. Wrappers (`command`, `env`,
    // `nice`, `timeout`, `sudo`, `xargs`, ...) are peeled to the program
    // they run; `xargs` hands it operands from stdin no word names.
    // Commands `find -exec` runs are analyzed the same way.
    Analysis AnalyzeWords(const std::vector<ReaderArg>& words, int depth,
                          bool operands_from_stdin) {
        Analysis analysis;
        if (words.empty() || depth > kMaxWrapperPeelDepth) return analysis;
        const ReaderArg& head = words.front();
        // What a reader or a cd hidden in words nobody can name means: their
        // reads and directory are unknown.
        const auto unknown_rest = [&](std::size_t from) {
            for (std::size_t i = from; i < words.size(); ++i) {
                if (words[i].kind != ReaderArg::Kind::kLiteral) continue;
                const std::string base = BasenameOf(words[i].text);
                if (IsKnownReader(base)) out_.read_targets_known = false;
                if (base == "cd" || base == "pushd" || base == "popd") {
                    out_.cd_targets_known = false;
                }
            }
        };
        if (head.kind != ReaderArg::Kind::kLiteral || head.text.empty()) {
            unknown_rest(1);
            return analysis;
        }
        const std::string base = BasenameOf(head.text);
        const std::vector<ReaderArg> args(words.begin() + 1, words.end());

        if (const auto wrapped = WrappedProgram(base, args)) {
            if (*wrapped == std::string::npos) {
                unknown_rest(1);
                return analysis;
            }
            if (base == "xargs") {
                // xargs -a FILE reads FILE.
                for (std::size_t i = 0; i + 1 < *wrapped; ++i) {
                    if (args[i].kind == ReaderArg::Kind::kLiteral && args[i].text == "-a") {
                        AddRead(args[i + 1]);
                    }
                }
            }
            const std::vector<ReaderArg> inner(args.begin() + static_cast<long>(*wrapped),
                                               args.end());
            AnalyzeWords(inner, depth + 1, operands_from_stdin || base == "xargs");
            return analysis;
        }

        if (base == "cd" || base == "pushd") {
            const auto target = std::find_if(args.begin(), args.end(), [](const ReaderArg& arg) {
                return !(arg.kind == ReaderArg::Kind::kLiteral && arg.text.size() > 1 &&
                         arg.text[0] == '-' && arg.text.find_first_not_of("0123456789", 1) !=
                                                   std::string::npos);
            });
            // $HOME, `cd -`, a computed one, `pushd +N`/`-N` (a stack index):
            // a directory this scan cannot name.
            if (operands_from_stdin || target == args.end() ||
                target->kind != ReaderArg::Kind::kLiteral || target->text == "-" ||
                target->text.front() == '+' || target->text.front() == '-') {
                out_.cd_targets_known = false;
            } else {
                out_.cd_targets.push_back(target->text);
            }
            return analysis;
        }
        if (base == "popd") {
            out_.cd_targets_known = false;
            return analysis;
        }
        if (!IsKnownReader(base)) return analysis;

        const ReaderCall call = AnalyzeReader(base, args);
        for (const auto& read : call.reads) {
            if (read.kind == ReaderArg::Kind::kLiteral && read.text.find("{}") != std::string::npos &&
                depth > 0) {
                analysis.reads_found_files = true;  // find's `{}`: the files it found
                continue;
            }
            AddRead(read, call.recursive ? &call : nullptr);
        }
        // xargs adds operands from its input that no word names: like what any
        // program reads by itself, they are not judged (not a sandbox).
        if (call.reads_unknown) out_.read_targets_known = false;
        // A reader's write flags are writes, judged like an output redirect.
        for (const auto& write : call.writes) {
            out_.writes_files = true;
            out_.allow_eligible = false;
            if (write.kind == ReaderArg::Kind::kLiteral) {
                out_.write_targets.push_back(write.text);
            } else {
                out_.write_targets_known = false;
            }
        }
        if (call.writes_unknown) {
            out_.writes_files = true;
            out_.allow_eligible = false;
            out_.write_targets_known = false;
        }
        // A command it runs is a stage of its own -- an allow must cover it,
        // a deny sees it (`find . -exec rm {} ;` runs `rm {}`) -- and is
        // analyzed in turn: a reader handed `{}` reads every file find
        // found, so find's start directories are read whole.
        for (const auto& run : call.runs) {
            std::string stage;
            for (const auto& word : run) stage += (stage.empty() ? "" : " ") + word.text;
            AddUnique(out_.stages, stage);
            if (run.front().kind == ReaderArg::Kind::kLiteral) {
                Record(out_, run.front().text);
            } else {
                out_.complete = false;
            }
            if (AnalyzeWords(run, depth + 1, false).reads_found_files) {
                const ReaderCall everything;  // find's own tests are not filters here
                for (const auto& start : call.reads) AddRead(start, &everything);
            }
        }
        if (call.runs_unknown) out_.complete = false;
        analysis.pure_filter = depth == 0 && IsPipeFilterProgram(base) && IsPureFilter(call);
        return analysis;
    }

    // One file a reader reads; with `recursive`, every file under it that
    // the call's filters leave in.
    void AddRead(const ReaderArg& read, const ReaderCall* recursive = nullptr) {
        std::optional<std::string> path;
        if (read.kind == ReaderArg::Kind::kLiteral) {
            path = read.text;
        } else if (read.kind == ReaderArg::Kind::kGlob) {
            path = GlobReadDir(read.text);
        }
        if (!path) {
            out_.read_targets_known = false;
            return;
        }
        out_.read_targets.push_back(*path);
        if (recursive != nullptr) {
            out_.recursive_read_targets.push_back(
                {*path, recursive->include, recursive->exclude, recursive->exclude_dir});
        }
    }

    // Inside the `((...))` header of a C-style for, not its body.
    static bool InArithmeticForHeader(TSNode node) {
        for (TSNode up = ts_node_parent(node); !ts_node_is_null(up); up = ts_node_parent(up)) {
            const std::string_view type = ts_node_type(up);
            if (type == "c_style_for_statement") return true;
            if (type == "do_group" || type == "compound_statement") return false;
        }
        return false;
    }

    static bool IsRedirect(std::string_view type) {
        return type == "file_redirect" || type == "herestring_redirect" ||
               type == "heredoc_redirect";
    }

    // The grammar lets a file redirect's destination run on over several
    // words (`> /dev/null -rf /`), but the shell takes one: the rest are the
    // command's arguments, and a rule has to see them. A closing `>&-` takes
    // no destination, so every word after it is the command's. A heredoc
    // takes the words after its start the same way (`head <<EOF -n 5`).
    void AppendStrayWords(TSNode redirect, std::vector<Piece>& pieces) const {
        const std::string_view kind = ts_node_type(redirect);
        if (kind == "heredoc_redirect") {
            bool raw = false;
            const std::uint32_t all = ts_node_child_count(redirect);
            for (std::uint32_t i = 0; i < all; ++i) {
                const char* field = ts_node_field_name_for_child(redirect, i);
                if (field == nullptr || std::string_view(field) != "argument") continue;
                pieces.push_back({ts_node_child(redirect, i), raw, false});
                raw = true;
            }
            return;
        }
        if (kind != "file_redirect") return;
        bool skip_destination = true;
        const std::uint32_t all = ts_node_child_count(redirect);
        for (std::uint32_t i = 0; i < all; ++i) {
            const TSNode child = ts_node_child(redirect, i);
            if (ts_node_is_named(child)) continue;
            const std::string_view op = NodeText(child, src_);
            if (op == ">&-" || op == "<&-") skip_destination = false;
        }
        bool raw = false;
        const std::uint32_t n = ts_node_named_child_count(redirect);
        for (std::uint32_t i = 0; i < n; ++i) {
            const TSNode child = ts_node_named_child(redirect, i);
            if (std::string_view(ts_node_type(child)) == "file_descriptor") continue;
            if (skip_destination) {
                skip_destination = false;
                continue;
            }
            pieces.push_back({child, raw, false});
            raw = true;
        }
    }

    // A redirect after a statement (`ls | rm > /dev/null -r /`) is the whole
    // statement's in this grammar, but the shell gives it -- and its stray
    // words -- to the last simple command: they are that command's
    // arguments, recorded before its stage is (a parent is visited first).
    // A compound statement takes no words after its redirect: the shell
    // refuses the line, and the scan does not claim to have understood it.
    void AttributeStrayWords(TSNode statement) {
        std::vector<Piece> words;
        const std::uint32_t n = ts_node_named_child_count(statement);
        for (std::uint32_t i = 0; i < n; ++i) {
            const TSNode child = ts_node_named_child(statement, i);
            if (IsRedirect(ts_node_type(child))) AppendStrayWords(child, words);
        }
        if (words.empty()) return;
        TSNode last = ts_node_child_by_field_name(statement, "body", 4);
        while (!ts_node_is_null(last)) {
            const std::string_view type = ts_node_type(last);
            if (type == "command") {
                stray_.emplace_back(last.id, std::move(words));
                return;
            }
            if (type == "redirected_statement") {
                last = ts_node_child_by_field_name(last, "body", 4);
            } else if (type == "negated_command") {
                last = ts_node_named_child(last, 0);  // `! ls > /dev/null -la`
            } else if (type == "pipeline" || type == "list") {
                last = ts_node_named_child(last, ts_node_named_child_count(last) - 1);
            } else {
                break;
            }
        }
        out_.complete = false;
    }

    static void AddUnique(std::vector<std::string>& into, std::string text) {
        if (std::find(into.begin(), into.end(), text) == into.end()) {
            into.push_back(std::move(text));
        }
    }

    // The pieces' source text. Neighbours keep the text between them as
    // written (`a  "b"`); where something was cut out (a redirect, a demoted
    // keyword) one space joins what is left, so the stage reads as if the
    // cut part was never there.
    std::string JoinPieces(const std::vector<Piece>& pieces, bool with_prefix) const {
        std::string out;
        const Piece* previous = nullptr;
        for (const Piece& piece : pieces) {
            if (piece.prefix && !with_prefix) continue;
            if (previous != nullptr) {
                if (piece.raw_join) {
                    const auto from = ts_node_end_byte(previous->node);
                    out.append(src_.substr(from, ts_node_start_byte(piece.node) - from));
                } else {
                    out += ' ';
                }
            }
            out.append(NodeText(piece.node, src_));
            previous = &piece;
        }
        return std::string(Trim(out));
    }

    // Returns true when the name was handled as a literal (recorded, or
    // reserved-word arguments recorded); false means "computed, not named" and
    // the CALLER descends into the children on the shared stack.
    bool HandleCommandName(TSNode node) {
        std::string text;
        bool literal = true;
        const std::uint32_t n = ts_node_named_child_count(node);
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!CollectLiteral(ts_node_named_child(node, i), src_, text)) {
                literal = false;
                break;
            }
        }
        if (!literal) return false;
        HandleLiteralName(node, std::move(text));
        return true;
    }

    void HandleLiteralName(TSNode node, std::string text) {
        if (RunsUnnamedCode(text)) {
            Record(out_, std::move(text));
            out_.complete = false;
            return;
        }
        // Reserved words only count unquoted, as RecordStage decides too:
        // `'time' -o f git status` runs the time BINARY, which must be named
        // like any other program. `command`/`builtin` are builtins, which
        // the shell finds whether quoted or not.
        const std::string_view raw = Trim(NodeText(node, src_));
        const bool reserved =
            raw.find_first_of("'\"") == std::string_view::npos && IsReservedWord(text);
        if (reserved || IsProgramWrapper(text)) {
            // time/coproc sit in the command slot without being commands
            // because this grammar does not structure them; `command` and
            // `builtin` ARE ordinary literal command names to the grammar,
            // but run their own next argument as a program exactly the way
            // `time` does. Either way the real program is the FIRST word
            // after this one. Recording every literal argument that follows
            // over-discloses (non-programs like `-rf` fail PATH resolution
            // and contribute no grant offer), which errs toward more keys in
            // the conjunction -- the direction this design already accepts
            // everywhere else. But if that first word is not itself a
            // literal (`time $X foo`), the real program was never named at
            // all: falling through to "record the literal args that follow"
            // would report complete=true on a disclosure that silently
            // dropped the one program that matters, the exact invariant
            // violation the header comment calls out.
            const TSNode parent = ts_node_parent(node);
            const std::uint32_t n = ts_node_named_child_count(parent);
            const bool wrapper = IsProgramWrapper(text);
            bool seen_reserved = false;
            bool is_program_slot = true;  // first child strictly after `node`
            for (std::uint32_t i = 0; i < n; ++i) {
                const TSNode child = ts_node_named_child(parent, i);
                if (child.id == node.id) {
                    seen_reserved = true;
                    continue;  // the reserved word itself
                }
                if (!seen_reserved) continue;  // a leading variable_assignment
                std::string arg;
                const bool ok = CollectLiteral(child, src_, arg);
                if (ok && is_program_slot && wrapper && !arg.empty() && arg.front() == '-') {
                    // `command`/`builtin` accept option flags (-p/-v/-V)
                    // before the real program; this scanner does not parse
                    // them, so a flag-shaped word right here means the real
                    // program is a slot further than assumed -- fail closed
                    // rather than naming the flag as if it were the program.
                    out_.complete = false;
                } else if (ok) {
                    Record(out_, std::move(arg));
                } else if (is_program_slot) {
                    out_.complete = false;
                }
                is_program_slot = false;
            }
            return;
        }
        // An empty spelling ('' foo) records nothing and runs nothing: Record
        // skips empty, and the empty-words rule at the bottom of ScanCommand
        // fails the whole disclosure closed.
        Record(out_, std::move(text));
    }

public:
    // The command line without its inert redirects, each cut with the
    // whitespace before it: ScanResult::line.
    std::string LineWithoutInert() const {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> cuts = inert_;
        std::sort(cuts.begin(), cuts.end());
        std::string out;
        std::uint32_t at = 0;
        for (const auto& [start, end] : cuts) {
            if (start < at) continue;  // nested in a cut already made
            std::string_view kept = src_.substr(at, start - at);
            const auto last = kept.find_last_not_of(" \t");
            kept = last == std::string_view::npos ? std::string_view() : kept.substr(0, last + 1);
            out.append(kept);
            at = end;
        }
        out.append(src_.substr(at));
        return std::string(Trim(out));
    }

private:
    std::string_view src_;
    ScanResult& out_;
    // Stray redirect words by the command they belong to (AttributeStrayWords).
    std::vector<std::pair<const void*, std::vector<Piece>>> stray_;
    // The byte ranges of the inert redirects (LineWithoutInert).
    std::vector<std::pair<std::uint32_t, std::uint32_t>> inert_;
};

}  // namespace

ScanResult ScanCommand(std::string_view command) {
    ScanResult result;

    // A parser per call: commands are small, Disclose is per-tool-call rather
    // than hot, and a shared parser would need a lock for no measurable gain.
    // All tree-sitter state here is call-local, so concurrent Disclose calls
    // from different session workers cannot touch each other.
    std::unique_ptr<TSParser, ParserDeleter> parser(ts_parser_new());
    if (!parser || !ts_parser_set_language(parser.get(), tree_sitter_bash())) {
        // A grammar the core runtime cannot load (ABI drift after an upgrade)
        // makes every disclosure incomplete: every bash call prompts. The
        // safe degradation -- and loud, since every complete-checking test
        // fails with it.
        result.complete = false;
        result.allow_eligible = false;
        result.cwd_moves = true;
        result.write_targets_known = false;
        result.read_targets_known = false;
        result.line = std::string(Trim(command));
        return result;
    }
    std::string without_inert;
    std::unique_ptr<TSTree, TreeDeleter> tree(ts_parser_parse_string(
        parser.get(), nullptr, command.data(), static_cast<std::uint32_t>(command.size())));
    if (tree) {
        // THE POSTURE THIS OWES ITS CALLER: tree-sitter is error-recovering --
        // built for editors, it produces a tree for input it does not
        // understand rather than refusing. So the grammar does not hand you
        // correctness for free: a parse containing ERROR or MISSING nodes is a
        // first-class "I did not understand this", and it maps onto
        // complete = false. has_error covers the whole tree including the
        // unnamed tokens (a missing `)` or `fi`) that a named-children walk
        // never visits. Skipping this check would trade the known-shape bug
        // of the hand-rolled scanner for an unknown-shape one.
        if (ts_node_has_error(ts_tree_root_node(tree.get()))) result.complete = false;
        Walker walker(command, result);
        walker.Run(ts_tree_root_node(tree.get()));
        without_inert = walker.LineWithoutInert();
    } else {
        result.complete = false;
    }

    // Nothing nameable at all -- an empty command, one made entirely of
    // constructs we could not resolve, or one whose only "command" is grammar.
    // Either way there is nothing to grant, and a complete disclosure with
    // nothing in it would satisfy the conjunction vacuously.
    if (result.command_words.empty()) result.complete = false;
    // Only a parse that understood the line may drop text from it.
    result.line = result.complete ? std::move(without_inert) : std::string(Trim(command));

    // Allow rules act on stages only when the parse named every program and
    // nothing writes a file. Anything shakier degrades to whole-line matching
    // for ask/deny and to the category default for allow -- never to a wider
    // allow than the operator wrote.
    if (!result.complete || result.stages.empty()) result.allow_eligible = false;
    // A target is relative to the shell's cwd as the command STARTS: one that
    // moves first (`cd d && x > f`, a subshell's cd) puts it elsewhere.
    for (const auto& word : result.command_words) {
        if (word == "cd" || word == "pushd" || word == "popd") result.cwd_moves = true;
    }
    // An incomplete parse may hide a program -- a cd among them (`\cd /tmp
    // && echo x > f`) -- so no target is known relative to anything.
    if (!result.complete) result.cwd_moves = true;
    // A literal cd leaves the targets literal: the tool judges them in each
    // directory the shell may be in (cd_targets). One the scan cannot follow
    // leaves no target where it reads.
    if (result.cwd_moves && (!result.complete || !result.cd_targets_known)) {
        result.write_targets_known = false;
    }
    // Nothing written, nothing to locate -- but only a complete parse saw
    // everything: an incomplete one may hide a write, so it keeps "unknown".
    if (!result.writes_files && result.complete) result.write_targets_known = true;
    return result;
}

}  // namespace minimal::tools_bash
