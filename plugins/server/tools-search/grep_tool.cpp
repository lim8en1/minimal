#include "grep_tool.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <re2/re2.h>

#include "glob_matcher.hpp"
#include "minimal/tools/arguments.hpp"
#include "minimal/tools/path_confinement.hpp"
#include "tree_walker.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/policy.hpp"

namespace minimal::tools_search {
namespace {

using tools::PermissionDisclosure;
using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

// grep's matching lines, or grep_files' files: what one output line is, and
// so what head_limit and offset count.
enum class Shape { kLines, kFiles };

// NUL within the first tools::kBinarySniffBytes: the same binary heuristic
// file_access's read_window uses, so the two tools agree on what "text" means.
bool LooksBinary(std::string_view text) {
    const auto window = std::min<std::size_t>(text.size(), tools::kBinarySniffBytes);
    return text.substr(0, window).find('\0') != std::string_view::npos;
}

// Whether the pattern can drive a whole-buffer pre-filter. The pre-filter
// runs the pattern once over the entire file in (?m) mode, so `^`/`$` still
// mean line start/end; a file with no hit there has no matching line, and
// only files that DO hit pay for line splitting and per-line matching. A
// false positive is harmless (the per-line pass stays authoritative), but a
// false negative would silently drop matches, so anything whose meaning
// changes between "one line" and "the whole buffer" opts out: `\A`/`\z`
// (text start/end -- a line's start is not the buffer's) and a flag group
// that could turn multi-line back off (`(?-m)`, `(?i-m)`, ...).
bool PrefilterSafe(std::string_view pattern) {
    if (pattern.find("\\A") != std::string_view::npos) return false;
    if (pattern.find("\\z") != std::string_view::npos) return false;
    for (std::size_t pos = pattern.find("(?"); pos != std::string_view::npos;
         pos = pattern.find("(?", pos + 2)) {
        std::size_t i = pos + 2;
        while (i < pattern.size() && std::isalpha(static_cast<unsigned char>(pattern[i]))) ++i;
        if (i < pattern.size() && pattern[i] == '-') return false;
    }
    return true;
}

// RE2 logs every failed compile to stderr by default. Model-authored
// patterns fail routinely, and the error already reaches the model as the
// tool result -- the server log is not the place for it.
re2::RE2::Options QuietOptions() {
    re2::RE2::Options options;
    options.set_log_errors(false);
    return options;
}

// A model-authored integer field, read at full width and clamped into
// [lo, hi] BEFORE it is narrowed: `get<int>()` on 4294967301 wraps to 5 -- a
// head_limit the model never asked for, with no error to tell it so. The
// caller has already run CheckArguments, so `5.0` arrives here as 5.
int ClampedInt(const nlohmann::json& value, int lo, int hi) {
    return static_cast<int>(std::clamp<std::int64_t>(tools::IntegerArgument(value), lo, hi));
}

// One merged block of consecutive output: a match plus its context window,
// with overlaps between neighbouring matches merged. Emitted or skipped as a
// unit -- context that belongs to a match is never split from it.
struct MatchBlock {
    int start_line = 0;  // inclusive, 0-based
    int end_line = 0;    // inclusive
    std::vector<int> match_lines;
};

std::vector<MatchBlock> BuildBlocks(const std::vector<int>& match_lines, int line_count,
                                     int context_before, int context_after) {
    // No window reaches past the file: a context near INT_MAX (the setting
    // has no ceiling) overflowed `match + context_after`.
    context_before = std::min(context_before, line_count);
    context_after = std::min(context_after, line_count);
    std::vector<MatchBlock> blocks;
    for (const int match : match_lines) {
        if (!blocks.empty()) {
            auto& prev = blocks.back();
            // Merge when this match's window overlaps the previous block or
            // starts on the line right after it -- contiguous output reads
            // as one hunk. Any real gap (even one line) is a separate block
            // with a `--` separator, as in ripgrep.
            if (match - context_before <= prev.end_line + 1) {
                prev.end_line = std::min(line_count - 1, match + context_after);
                prev.match_lines.push_back(match);
                continue;
            }
        }
        blocks.push_back(MatchBlock{std::max(0, match - context_before),
                                    std::min(line_count - 1, match + context_after),
                                    {match}});
    }
    return blocks;
}

// Per-invocation accumulator. Everything the per-file scan needs to share
// lives here, so ScanFile stays a function of (file, run) rather than a
// ten-parameter friendship.
//
// head_limit and offset count OUTPUT LINES, one unit for the whole call: a
// file (grep_files) or a matching or context line (grep). `--` separators
// are not lines. A page may start or end inside a block; the next page goes
// on from the next line.
struct GrepRun {
    GrepRun(Shape shape, int context_before, int context_after, int head_limit, int offset,
            ToolContext& ctx, std::string path_prefix, const SearchSettings& settings)
        : settings(settings),
          shape(shape),
          context_before(context_before),
          context_after(context_after),
          head_limit(head_limit),
          offset(offset),
          ctx(ctx),
          path_prefix(std::move(path_prefix)) {}

    // The call's one snapshot of the settings: a reconfigure mid-walk must
    // not mix two configs' caps in one answer.
    const SearchSettings& settings;
    Shape shape;
    int context_before;
    int context_after;
    int head_limit;   // output lines to show
    int offset;       // output lines withheld from the top
    ToolContext& ctx;
    // Prepended to every emitted path: project-root-relative -- read's own
    // coordinate system -- or the absolute walk root outside the project, so
    // a result line is a literal read argument whatever the search root was.
    // "" when the search root IS the project root (or a file directly in it).
    std::string path_prefix;

    int total_lines = 0;       // output lines of every scanned file, shown or not
    int matching_lines = 0;    // matching lines of every scanned file
    int files_with_matches = 0;
    int emitted = 0;           // output lines shown
    int skipped = 0;           // output lines withheld by the offset
    bool budget_exhausted = false;
    // Files the SCAN (not the walker) left unsearched -- disclosed alongside
    // the walker's own counts, never silently folded into "no matches".
    int skipped_oversize = 0;   // grew past max_file_bytes between stat and read
    int skipped_by_rules = 0;   // withheld by the operator's path rules
    int skipped_unreadable = 0; // could not be opened (not a symlink), or a read error mid-file
    std::string out;

    // Appends one line of output, streaming it to the running-tools panel.
    void Append(std::string_view line) {
        out.append(line);
        if (ctx.emit_output) ctx.emit_output(line);
    }

    // One output line, unless the offset withholds it. Returns false when
    // the budget is spent and the walk must stop.
    bool Line(const std::string& rendered, bool* block_shown) {
        if (skipped < offset) {
            skipped += 1;
            return true;
        }
        if (emitted >= head_limit) {
            budget_exhausted = true;
            return false;
        }
        // ripgrep's group separator, between blocks of one file -- and, as
        // there, only with context: without it every non-adjacent match is a
        // block, and a `--` between each doubled the page.
        if (block_shown != nullptr && !*block_shown && file_shown &&
            context_before + context_after > 0) {
            Append("--\n");
        }
        if (block_shown != nullptr) *block_shown = true;
        file_shown = true;
        Append(rendered);
        emitted += 1;
        return true;
    }

    // grep_files: one `path:N` line per file.
    bool ReportFile(const std::string& rel_path, int match_count) {
        total_lines += 1;
        matching_lines += match_count;
        files_with_matches += 1;
        file_shown = false;
        return Line(path_prefix + rel_path + ":" + std::to_string(match_count) + "\n", nullptr);
    }

    // grep: every block of one file, line by line, until the budget stops
    // us. Returns false to stop the walk.
    bool ReportBlocks(const std::string& rel_path, const std::vector<std::string_view>& lines,
                      const std::vector<MatchBlock>& blocks, int max_line_length) {
        files_with_matches += 1;
        // The whole file counts toward the totals, also past a stop: the
        // footer's total is then a lower bound, and says so.
        for (const auto& block : blocks) {
            total_lines += block.end_line - block.start_line + 1;
            matching_lines += static_cast<int>(block.match_lines.size());
        }
        file_shown = false;
        for (const auto& block : blocks) {
            bool block_shown = false;
            for (int line = block.start_line; line <= block.end_line; ++line) {
                const bool is_match =
                    std::binary_search(block.match_lines.begin(), block.match_lines.end(), line);
                std::string rendered =
                    path_prefix + rel_path + (is_match ? ":" : "-") + std::to_string(line + 1) + ":";
                auto text = lines[line];
                if (static_cast<int>(text.size()) > max_line_length) {
                    // Cut on a code-point boundary: a byte cut mid-sequence
                    // reaches the model as U+FFFD.
                    rendered +=
                        common::TruncateUtf8Bytes(text, static_cast<std::size_t>(max_line_length)) +
                        " [...truncated]\n";
                } else {
                    rendered += std::string(text) + "\n";
                }
                if (!Line(rendered, &block_shown)) return false;
            }
        }
        return true;
    }

private:
    bool file_shown = false;  // a line of the current file is out: a new block gets `--`
};

// The fields both tools take, with their descriptions.
nlohmann::json PatternField() {
    return {{"type", "string"}, {"description", "Regular expression to match"}};
}
nlohmann::json PathField() {
    return {{"type", "string"},
            {"description", "File or directory to search (default: project root), relative to "
                            "the project root, or absolute. A path outside the project needs "
                            "permission and may be refused."}};
}
nlohmann::json GlobField() {
    return {{"type", "string"},
            {"description", "Only search files matching this glob (omitted: no filter). Without "
                            "`/`, matches names at any depth (`*.py` = every .py file); with "
                            "`/`, anchored at `path`: with path `src`, use `**/*.{h,cpp}`, not "
                            "`src/**/*.{h,cpp}`"}};
}
nlohmann::json CaseField() {
    return {{"type", "boolean"}, {"description", "Ignore case (default false)"}};
}
nlohmann::json HeadLimitField(const char* unit) {
    return {{"type", "integer"},
            {"description", std::string("Maximum ") + unit +
                                " to return. Omitted or <= 0: a default applies; over the cap: "
                                "clipped (the footer says so)."}};
}
nlohmann::json OffsetField(const char* unit) {
    return {{"type", "integer"},
            {"description", std::string("How many ") + unit +
                                " of the result to skip first (default 0). When head_limit cut "
                                "the result, the footer gives the next value."}};
}

// grep (matching lines) and grep_files (the files that match): one search,
// two tools. One tool with an output mode carried context fields that one
// mode refused, and a head_limit whose unit changed with the mode.
class GrepTool : public tools::Tool {
public:
    GrepTool(std::shared_ptr<const common::LiveValue<SearchSettings>> live, Shape shape)
        : shape_(shape), live_(std::move(live)) {
        spec_.name = shape == Shape::kLines ? "grep" : "grep_files";
        spec_.definition.name = spec_.name;
        if (shape == Shape::kLines) {
            // grep_files states the same contract on its own: a preset may
            // enable it without grep, and "as in grep" then named nothing.
            spec_.definition.description =
                "Search file contents with a regex (RE2 syntax: no backreferences or "
                "lookarounds) and return the matching lines: `path:N:text` per matching line, "
                "`path-N:text` per context line, `--` between context blocks. Each line is "
                "matched on its own: a pattern cannot span lines, and `^`/`$` anchor at each "
                "line's start and end. Paths are relative to the project root, not to `path`; "
                "absolute (canonical) when `path` is outside the project. Gitignored paths, "
                "binary files, symlinks and .git/.hg are skipped and not counted, unless `path` "
                "names a gitignored or .git/.hg directory itself; the footer reports other "
                "skipped files, an early stop, and a cut by head_limit with the offset of the "
                "next page. To list only the files that match, use {tool:grep_files}. If the "
                "total is far more than you need, narrow pattern, path or glob instead of "
                "paging.";
            spec_.definition.input_schema = {
                {"type", "object"},
                {"properties",
                 {{"pattern", PatternField()},
                  {"path", PathField()},
                  {"glob", GlobField()},
                  {"case_insensitive", CaseField()},
                  {"context_before",
                   {{"type", "integer"},
                    {"description", "Context lines above each match (default 0); capped (the "
                                    "result says so)"}}},
                  {"context_after",
                   {{"type", "integer"},
                    {"description", "Context lines below each match (default 0); capped (the "
                                    "result says so)"}}},
                  {"head_limit", HeadLimitField("lines (matching and context)")},
                  {"offset", OffsetField("lines")}}},
                {"required", nlohmann::json::array({"pattern"})}};
            spec_.definition.input_schema["additionalProperties"] = false;
        } else {
            spec_.definition.description =
                "List the files whose contents match a regex, one `path:N` line each (N: how "
                "many of the file's lines match). The pattern, paths, skipped files and the "
                "footer work as in {tool:grep}.";
            spec_.definition.input_schema = {
                {"type", "object"},
                {"properties",
                 {{"pattern", PatternField()},
                  {"path",
                   {{"type", "string"},
                    {"description", "File or directory to search (default: project root), as "
                                    "in {tool:grep}"}}},
                  {"glob",
                   {{"type", "string"},
                    {"description", "Only search files matching this glob (omitted: no "
                                    "filter), as in {tool:grep}"}}},
                  {"case_insensitive", CaseField()},
                  {"head_limit", HeadLimitField("files")},
                  {"offset", OffsetField("files")}}},
                {"required", nlohmann::json::array({"pattern"})}};
            spec_.definition.input_schema["additionalProperties"] = false;
        }
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    // grep reads file CONTENT: `grep(path=".env", pattern=".")` dumped a
    // dotenv file with no prompt while read/write/edit denied it. A search
    // ROOTED at a dotenv file hits the default deny like read does, and a
    // directory walk withholds dotenv files through ctx.path_permitted -- the
    // same default rules, applied per walked file.
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        if (!input.contains("path") || !input.at("path").is_string()) return std::nullopt;
        return input.at("path").get<std::string>();
    }

    // The tool row's one-liner: "TODO in src (*.cpp)" rather than the JSON.
    std::string Summary(const nlohmann::json& input) const override {
        const auto pattern = input.find("pattern");
        if (pattern == input.end() || !pattern->is_string()) return {};
        std::string summary = pattern->get<std::string>();
        if (const auto path = ExtractPath(input)) summary += " in " + *path;
        if (const auto glob = input.find("glob"); glob != input.end() && glob->is_string()) {
            summary += " (" + glob->get<std::string>() + ")";
        }
        return summary;
    }

    // See GlobTool::Disclose: names the pattern and the search root instead
    // of just the tool's name.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        if (!input.contains("pattern") || !input.at("pattern").is_string()) {
            disclosure.summary = spec_.name + ": <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        const auto pattern = input.at("pattern").get<std::string>();
        std::string path = ".";
        if (input.contains("path") && input.at("path").is_string()) {
            path = input.at("path").get<std::string>();
        }
        disclosure.summary =
            spec_.name + ": " + pattern + " in " + DisclosedSearchRoot(ctx.project_root, path);
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        // --- input validation. The MODEL writes this input, so every field's
        // type is checked against the schema before any is read: a
        // wrong-typed field is an ordinary mistake, reported as an error
        // result. "integer" is the schema's, as read takes it: 5.0 is one.
        if (auto problems = tools::CheckArguments(spec_.name, spec_.definition.input_schema, input);
            !problems.empty()) {
            return Error(std::move(problems));
        }
        const auto pattern = input.at("pattern").get<std::string>();
        if (pattern.empty()) return Error("pattern must not be empty");

        const bool case_insensitive = input.value("case_insensitive", false);

        // Clamped to grep_max_context_lines, and the clamp is disclosed like
        // head_limit's: a model that asked for 50 lines and silently got 10
        // reads the missing context as absent from the file. grep_files has
        // no context fields, so it reads none.
        // One snapshot for the whole call (LiveValue's rule): S() per field
        // could mix two configurations' limits in one result.
        const SearchSettings settings = S();
        const int max_context = settings.grep_max_context_lines;
        int context_before = 0;
        int context_after = 0;
        bool context_clamped = false;
        if (shape_ == Shape::kLines && input.contains("context_before")) {
            const int requested =
                ClampedInt(input.at("context_before"), 0, std::numeric_limits<int>::max());
            context_before = std::min(requested, max_context);
            context_clamped = context_clamped || requested > max_context;
        }
        if (shape_ == Shape::kLines && input.contains("context_after")) {
            const int requested =
                ClampedInt(input.at("context_after"), 0, std::numeric_limits<int>::max());
            context_after = std::min(requested, max_context);
            context_clamped = context_clamped || requested > max_context;
        }
        // The model's head_limit is a REQUEST, not the ceiling: grep_max_results
        // is the configured absolute bound ("the absolute ceiling on collected
        // results", search_settings.hpp). It was parsed, tested -- and read by
        // nothing, so `head_limit: 2000000000` in content mode accumulated
        // unboundedly, bounded only by the walk timeout. Lines for grep,
        // files for grep_files: one unit per tool, both settings' unit.
        // A cap the model asked past is disclosed; the configured default
        // sitting over the ceiling is configuration, applied silently (glob's
        // rule) -- the model asked for nothing, so "clipped" would mislead it.
        int head_limit = std::min(settings.grep_default_head_limit, settings.grep_max_results);
        bool clamped = false;
        if (input.contains("head_limit")) {
            const int requested =
                ClampedInt(input.at("head_limit"), 0, std::numeric_limits<int>::max());
            if (requested > settings.grep_max_results) {
                head_limit = settings.grep_max_results;
                clamped = true;
            } else if (requested > 0) {
                head_limit = requested;
            }
        }

        const int offset = input.contains("offset")
                               ? ClampedInt(input.at("offset"), 0, std::numeric_limits<int>::max())
                               : 0;

        re2::RE2::Options regex_options = QuietOptions();
        // RE2 spells the knob as case_sensitive; false is what the model's
        // `case_insensitive: true` asks for.
        regex_options.set_case_sensitive(!case_insensitive);
        const re2::RE2 matcher(pattern, regex_options);
        if (!matcher.ok()) {
            return Error("invalid regex: " + std::string(matcher.error()));
        }
        // The whole-buffer pre-filter (see PrefilterSafe). Absent when the
        // pattern opts out or the (?m) form fails to compile for any reason;
        // every file then takes the per-line path, which is always correct.
        std::optional<re2::RE2> prefilter;
        if (PrefilterSafe(pattern)) {
            prefilter.emplace("(?m)(?:" + pattern + ")", regex_options);
            if (!prefilter->ok()) prefilter.reset();
        }

        // The optional glob filter. Same anchoring rule as gitignore, and as
        // the glob tool: a glob without `/` matches a basename at any depth;
        // one with `/` is anchored to the search root; a trailing `/` names
        // directories (`build/`: any directory named build), so the filter
        // takes the files under them.
        std::optional<re2::RE2> file_filter;
        if (input.contains("glob")) {
            auto glob = input.at("glob").get<std::string>();
            if (glob.empty()) return Error("glob must not be empty");
            // As glob's pattern: an absolute or `..` glob can never match a
            // walk-relative path, and "No matches found" would be a false
            // negative stated as fact.
            if (const auto problem = WalkRelativeGlobProblem(glob)) {
                return Error("glob " + *problem);
            }
            bool dir_only = false;
            while (glob.size() > 1 && glob.back() == '/') {
                glob.pop_back();
                dir_only = true;
            }
            const bool anchored = glob.find('/') != std::string::npos;
            // A leading `./` only anchors, as in glob's pattern.
            while (glob.starts_with("./")) glob.erase(0, 2);
            // kBraceAlternation: the schema advertises `src/**/*.{h,cpp}`, and
            // gitignore deliberately does NOT get this flag (braces are literal
            // there) -- the two callers must not silently agree to differ.
            const auto source = GlobToRegex(glob, GlobFlags::kBraceAlternation);
            if (!source) return Error("invalid glob: " + glob);
            file_filter.emplace((anchored ? "^" : "(?:.*/)?") + *source + (dir_only ? "/.*$" : "$"),
                                QuietOptions());
            if (!file_filter->ok()) return Error("invalid glob: " + glob);
        }

        const std::string search_root =
            input.contains("path") ? input.at("path").get<std::string>() : std::string(".");
        const auto resolved = tools::confine(ctx.project_root, search_root, /*must_exist=*/true);
        if (!resolved.ok) return Error(resolved.error);

        // The search root may be a file (WalkTree reports it under its bare
        // filename), so the prefix is the file's PARENT directory in that
        // case -- OutputPathPrefix's file branch.
        const bool root_is_dir = std::filesystem::is_directory(resolved.absolute_path);
        GrepRun run(shape_, context_before, context_after, head_limit, offset, ctx,
                    OutputPathPrefix(resolved, root_is_dir), settings);

        WalkOptions options;
        options.timeout = std::chrono::steady_clock::duration{
            std::chrono::milliseconds(settings.grep_timeout_ms)};
        options.max_file_bytes = settings.grep_max_file_bytes;
        options.is_cancelled = ctx.is_cancelled;
        // A `path` scoped to a subdirectory must still honor the project
        // root's .gitignore, or `grep(path="src")` returns hits inside
        // `src/build/` that a root-level search would have excluded.
        options.boundary_root = ctx.project_root;

        const auto stats = WalkTree(
            resolved.absolute_path, options, [&](const WalkEntry& entry) {
                if (entry.is_dir) return true;  // reported for traversal only
                if (file_filter && !re2::RE2::FullMatch(re2::StringPiece(entry.rel_path.data(), entry.rel_path.size()), *file_filter)) {
                    return true;
                }
                // The permission gate resolved the call's PATH -- the walk
                // root -- so the operator's per-path rules (the default
                // dotenv deny, a `"**/secrets/**": deny`, an ask pattern) are
                // applied to each walked file here. Counted, so the skip is
                // disclosed rather than read as "no matches".
                if (ctx.path_permitted && !ctx.path_permitted(entry.absolute_path)) {
                    run.skipped_by_rules += 1;
                    return true;
                }
                return ScanFile(entry, matcher, prefilter ? &*prefilter : nullptr, run);
            });
        const int skipped_oversize = stats.skipped_oversize + run.skipped_oversize;
        const int skipped_errors = stats.skipped_errors + run.skipped_unreadable;

        // Disclosures (skips, early stops) are emitted even when nothing
        // matched -- "no matches" presented without the reason it saw only
        // part of the tree would be a false negative.
        if (run.out.empty()) {
            // "No matches found" is only honest when the tree had nothing:
            // an offset past the match count consumes matches silently, and
            // reporting that as "no matches" reads as a complete negative
            // over a tree that DID match.
            std::string headline =
                run.total_lines > 0
                    ? "nothing at offset " + std::to_string(offset) + " (" +
                          (stats.timed_out || stats.cancelled ? "at least " : "") +
                          std::to_string(run.total_lines) + " " + Unit() +
                          " in total -- lower the offset to see them)"
                    : "No matches found";
            const bool anything_to_disclose =
                skipped_oversize > 0 || stats.skipped_entries > 0 || stats.skipped_deep > 0 ||
                skipped_errors > 0 || run.skipped_by_rules > 0 || stats.timed_out ||
                stats.cancelled;
            if (!anything_to_disclose) return ToolResult{false, std::move(headline)};
            // The skip footers below say why the negative is only partial; the
            // headline still says what was (not) found, so the result never
            // reads as footers with no answer.
            run.Append(headline + "\n");
        }
        // Entries the walker could not read are disclosed even when something
        // DID match -- and when nothing did, they keep the empty result from
        // reading as a complete answer: "no matches" over a tree part of which
        // was never read would be a false negative stated as fact.

        // --- footer. The model has no structured channel, so the truncation
        // affordance must live in the text -- read's footer, same rule. A
        // walk that stopped before the whole tree was seen leaves the totals
        // a LOWER BOUND, and the footer says so.
        const bool walk_complete =
            !stats.timed_out && !stats.cancelled && !run.budget_exhausted;
        const bool partial = !walk_complete;
        // Nothing found shows no count: "0 of at least 0" says nothing the
        // headline and the partial-run lines below do not.
        if (!run.out.empty() && run.total_lines > 0 &&
            (partial || run.skipped > 0 || run.total_lines > run.emitted + run.skipped)) {
            OutFooter(run, partial);
        }
        if (stats.timed_out) {
            run.Append("(stopped early: timeout -- results are partial; narrow `path` or `glob`, "
                       "do not rerun unchanged)\n");
        }
        if (stats.cancelled) run.Append("(stopped early: cancelled)\n");
        if (skipped_oversize > 0) {
            run.Append("(" + std::to_string(skipped_oversize) +
                       " file(s) skipped: larger than " +
                       std::to_string(settings.grep_max_file_bytes) + " bytes)\n");
        }
        if (run.skipped_by_rules > 0) {
            run.Append("(" + std::to_string(run.skipped_by_rules) +
                       " file(s) withheld by permission rules; naming one as `path` asks for it, "
                       "unless a rule refuses it outright)\n");
        }
        if (clamped) {
            // The caps' values, never their setting names: the model can
            // ask for less, not edit plugins.d.
            run.Append("(head_limit clipped to the maximum of " +
                       std::to_string(settings.grep_max_results) + " results)\n");
        }
        if (context_clamped) {
            run.Append("(context_before/context_after clipped to the maximum of " +
                       std::to_string(max_context) + " line(s))\n");
        }
        if (stats.skipped_entries > 0) {
            run.Append("(" + std::to_string(stats.skipped_entries) +
                       " directory entries skipped: over the per-directory cap)\n");
        }
        if (stats.skipped_deep > 0) {
            run.Append("(" + std::to_string(stats.skipped_deep) +
                       " director(ies) skipped: deeper than the walk depth cap)\n");
        }
        if (skipped_errors > 0) {
            run.Append("(" + std::to_string(skipped_errors) +
                       " file(s)/director(ies) could not be read and were skipped)\n");
        }
        return ToolResult{false, std::move(run.out)};
    }

private:
    // What one output line is, as the footer counts it.
    std::string Unit() const { return shape_ == Shape::kLines ? "lines" : "files"; }

    // "(showing 251-500 of at least 812 lines; re-run with offset=500 for
    // more)": the page in the call's own unit, and the next offset.
    void OutFooter(GrepRun& run, bool partial) const {
        const int next = run.skipped + run.emitted;
        std::string line = "(showing " +
                           (run.emitted == 0 ? std::string("0")
                                             : std::to_string(run.skipped + 1) + "-" +
                                                   std::to_string(next)) +
                           " of " + (partial ? "at least " : "") +
                           std::to_string(run.total_lines) + " " + Unit();
        if (shape_ == Shape::kLines) {
            line += " (" + std::to_string(run.matching_lines) + " matching, in " +
                    std::to_string(run.files_with_matches) + " files)";
        }
        if (run.budget_exhausted && run.emitted > 0) {
            line += "; re-run with offset=" + std::to_string(next) + " for more";
        }
        line += ")\n";
        run.Append(line);
    }

    // Reads one file (whole, into memory, bounded by max_file_bytes), matches
    // per line, and reports into `run`. Returns false to stop the walk.
    bool ScanFile(const WalkEntry& entry, const re2::RE2& matcher, const re2::RE2* prefilter,
                  GrepRun& run) const {
        // O_NOFOLLOW narrows the walk-vs-open race: the walker vetoes
        // symlinks with symlink_status, but a symlink swapped in between that
        // check and this open would make a plain ifstream follow it outside
        // the search root. The veto is re-checked AT open time for the file
        // itself; ELOOP reads as "it is a symlink now" and the file is
        // skipped like any other unreadable candidate. A directory above it
        // swapped for a symlink mid-walk is still followed: the open is by
        // path, the window read has between confine and open (README).
        // O_NONBLOCK for the same race: a FIFO swapped in after the walker's
        // lstat would block this open (and every read) past the deadline
        // and any cancel. It changes nothing for the regular file read.
        // O_NOCTTY: a terminal swapped in must not become the server's.
        const int fd = ::open(entry.absolute_path.c_str(),
                              O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
        if (fd < 0) {
            // ELOOP is the symlink veto above and ENOENT a file deleted
            // mid-walk: neither hides content, so neither is counted. Any
            // other failure (EACCES on a chmod-000 file) leaves a file
            // unsearched, and a bare "No matches" would read as covering it.
            if (errno != ELOOP && errno != ENOENT) run.skipped_unreadable += 1;
            return true;
        }
        struct stat opened {};
        if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)) {
            ::close(fd);
            run.skipped_unreadable += 1;
            return true;
        }
        // The walker's size check is a stat taken before this open; a file
        // still being appended to (a live log) can be past the cap by now.
        // The read is bounded too, and crossing the cap skips the WHOLE file
        // (disclosed as oversize) -- a truncated prefix searched as if it
        // were the file would hide its tail without saying so. The binary
        // sniff runs as soon as its window is in, so a large binary is not
        // read in full just to be discarded.
        const std::int64_t cap = run.settings.grep_max_file_bytes;
        std::string text;
        char chunk[common::kReadChunkBytes];
        bool sniffed = false;
        for (;;) {
            const ssize_t got = ::read(fd, chunk, sizeof(chunk));
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) {
                ::close(fd);
                run.skipped_unreadable += 1;
                return true;
            }
            if (got == 0) break;
            text.append(chunk, static_cast<std::size_t>(got));
            if (!sniffed && text.size() >= tools::kBinarySniffBytes) {
                sniffed = true;
                if (LooksBinary(text)) {
                    ::close(fd);
                    return true;
                }
            }
            if (cap > 0 && static_cast<std::int64_t>(text.size()) > cap) {
                ::close(fd);
                run.skipped_oversize += 1;
                return true;
            }
        }
        ::close(fd);
        if (!sniffed && LooksBinary(text)) return true;

        // A CRLF file opts out of the pre-filter: (?m)`$` matches only before
        // `\n`, so `TODO$` would miss `TODO\r\n` there although the per-line
        // pass (which drops the CR) matches it -- a false negative.
        if (prefilter && text.find('\r') == std::string::npos &&
            !re2::RE2::PartialMatch(re2::StringPiece(text.data(), text.size()), *prefilter)) {
            return true;  // no line can match: skip the split and per-line pass
        }

        std::vector<std::string_view> lines;
        {
            // Views into `text`'s buffer -- substr() would hand back a
            // temporary std::string the view would dangle on.
            std::size_t start = 0;
            while (start < text.size()) {
                const auto nl = text.find('\n', start);
                if (nl == std::string_view::npos) {
                    lines.emplace_back(text.data() + start, text.size() - start);
                    break;
                }
                lines.emplace_back(text.data() + start, nl - start);
                start = nl + 1;
            }
            // CRLF files: one trailing CR is part of the line break, not the
            // line -- kept, it defeats `$` anchors and puts a raw control
            // character into the output.
            for (auto& line : lines) {
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            }
        }

        std::vector<int> match_lines;
        for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
            if (re2::RE2::PartialMatch(re2::StringPiece(lines[i].data(), lines[i].size()), matcher)) {
                match_lines.push_back(i);
            }
        }
        if (match_lines.empty()) return true;

        if (run.shape == Shape::kLines) {
            const auto blocks =
                BuildBlocks(match_lines, static_cast<int>(lines.size()),
                            run.context_before, run.context_after);
            return run.ReportBlocks(entry.rel_path, lines, blocks,
                                    run.settings.grep_max_line_length);
        }
        return run.ReportFile(entry.rel_path, static_cast<int>(match_lines.size()));
    }

    ToolSpec spec_;
    Shape shape_;
    // The current settings: a reconfigure swaps them between calls.
    SearchSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<SearchSettings>> live_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeGrepTool(LiveSearchSettings live) {
    return std::make_unique<GrepTool>(std::move(live), Shape::kLines);
}
std::unique_ptr<tools::Tool> MakeGrepTool(SearchSettings settings) {
    return MakeGrepTool(std::make_shared<common::LiveValue<SearchSettings>>(std::move(settings)));
}
std::unique_ptr<tools::Tool> MakeGrepFilesTool(LiveSearchSettings live) {
    return std::make_unique<GrepTool>(std::move(live), Shape::kFiles);
}
std::unique_ptr<tools::Tool> MakeGrepFilesTool(SearchSettings settings) {
    return MakeGrepFilesTool(
        std::make_shared<common::LiveValue<SearchSettings>>(std::move(settings)));
}

}  // namespace minimal::tools_search
