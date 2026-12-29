#include "glob_tool.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <re2/re2.h>

#include "glob_matcher.hpp"
#include "minimal/tools/path_confinement.hpp"
#include "tree_walker.hpp"

namespace minimal::tools_search {
namespace {

using tools::PermissionDisclosure;
using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

// One result row; ordered by `newer` in GlobTool::execute.
struct MatchedPath {
    std::string rel_path;
    bool is_dir = false;
    std::int64_t mtime_ns = 0;  // 0 when the mtime cannot be read
};

class GlobTool : public tools::Tool {
public:
    explicit GlobTool(std::shared_ptr<const common::LiveValue<SearchSettings>> live) : live_(std::move(live)) {
        spec_.name = "glob";
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Find files by glob pattern (supports *, ?, [...], {a,b} and **); matching "
            "directories are listed too, ending in `/`. Returns one path per line, newest first "
            "by modification time (for a directory: when an entry in it was last added or "
            "removed), capped at head_limit with a footer stating the total when more exist. "
            "Paths are relative to the project root, not to `path`; absolute (canonical) when "
            "`path` is outside the project. Gitignored paths, symlinks and .git/.hg are skipped "
            "and not counted, unless `path` names a gitignored or .git/.hg directory itself. "
            "Other skips (unreadable entries, walk caps, permission rules) and an early stop "
            "are reported in the result.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"pattern",
               {{"type", "string"},
                {"description",
                 "Without `/`, matches names at any depth (`*.md` = every .md file); with `/`, "
                 "anchored at `path`: `src/**/*.{hpp,cpp}` for one subtree, `./*.md` for the "
                 "top level only"}}},
              {"path",
               {{"type", "string"},
                {"description", "Directory to search (default: project root), relative to the "
                                "project root, or absolute. A path outside the project needs "
                                "permission and may be refused."}}},
              {"head_limit",
               {{"type", "integer"},
                {"description", "Maximum paths to return. Omitted or <= 0: a default applies; "
                                "over the cap: clipped (the footer says so when paths are listed)."}}}}},
            {"required", nlohmann::json::array({"pattern"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        if (!input.contains("path") || !input.at("path").is_string()) return std::nullopt;
        return input.at("path").get<std::string>();
    }

    // The tool row's one-liner: "src/**/*.cpp in lib" rather than the JSON.
    std::string Summary(const nlohmann::json& input) const override {
        const auto pattern = input.find("pattern");
        if (pattern == input.end() || !pattern->is_string()) return {};
        std::string summary = pattern->get<std::string>();
        if (const auto path = ExtractPath(input)) summary += " in " + *path;
        return summary;
    }

    // The base default named only "glob" -- neither the pattern nor where it
    // searches. glob is ReadOnly (usually pre-allowed), but an out-of-workdir
    // `path` or a stricter fallback.read_only still raises this prompt, and
    // it should say what it's about to read.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        if (!input.contains("pattern") || !input.at("pattern").is_string()) {
            disclosure.summary = "glob: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        const auto pattern = input.at("pattern").get<std::string>();
        std::string path = ".";
        if (input.contains("path") && input.at("path").is_string()) {
            path = input.at("path").get<std::string>();
        }
        disclosure.summary =
            "glob: " + pattern + " in " + DisclosedSearchRoot(ctx.project_root, path);
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        if (!input.contains("pattern") || !input.at("pattern").is_string()) {
            return Error("missing required string field: pattern");
        }
        const auto pattern = input.at("pattern").get<std::string>();
        if (pattern.empty()) return Error("pattern must not be empty");

        // Default search root is the project root itself; the executor has
        // already classified an explicit `path` for out-of-workdir purposes.
        // The MODEL writes this input: a non-string path is an ordinary
        // mistake, reported -- never silently reinterpreted as ".".
        std::string search_root(".");
        if (input.contains("path")) {
            if (!input.at("path").is_string()) return Error("path must be a string");
            search_root = input.at("path").get<std::string>();
        }
        const auto resolved =
            tools::confine(ctx.project_root, search_root, /*must_exist=*/true);
        if (!resolved.ok) return Error(resolved.error);
        // Output paths are project-root-relative -- read's own coordinate
        // system -- (absolute outside the project) so a returned path is a
        // literal read argument whatever the search root was. The walker keeps matching gitignore rules and glob
        // patterns against walk-root-relative rel_paths; the prefix joins at
        // emission only. (A file-valued `path` with a literal pattern names a
        // file, so the prefix is that file's parent directory.)
        const bool root_is_dir = std::filesystem::is_directory(resolved.absolute_path);
        const std::string path_prefix = OutputPathPrefix(resolved, root_is_dir);

        if (input.contains("head_limit") && !input.at("head_limit").is_number_integer()) {
            return Error("head_limit must be an integer");
        }
        // head_limit is read at full width and clamped BEFORE narrowing
        // (`value(..., int)` wrapped 4294967301 to 5), then capped at
        // glob_max_results -- the ceiling on paths one call returns. A cap
        // the model asked past is disclosed; the configured default sitting
        // over the ceiling is configuration, applied silently.
        int head_limit = std::min(S().glob_default_limit, S().glob_max_results);
        bool clamped = false;
        if (input.contains("head_limit")) {
            const auto& raw = input.at("head_limit");
            const std::int64_t requested =
                raw.is_number_unsigned()
                    ? static_cast<std::int64_t>(std::min<std::uint64_t>(
                          raw.get<std::uint64_t>(),
                          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
                    : raw.get<std::int64_t>();
            if (requested > S().glob_max_results) {
                head_limit = S().glob_max_results;
                clamped = true;
            } else if (requested > 0) {
                head_limit = static_cast<int>(requested);
            }
        }

        // Literal fast path: no metacharacters means at most one concrete
        // path, so the walk descends only the directories on the way to it
        // (WalkOptions::admit). It is still a WALK, not a join onto the root:
        // a join answered `build/out.txt` (gitignored) and `.git/config`
        // (VCS internals) that `**/*` excludes, and confining the join to the
        // project root hid files under an operator-permitted outside `path`.
        // Through the walker a literal sees exactly what a wildcard would --
        // ignore rules, the .git/.hg skip, no symlink followed, the per-path
        // permission rules -- and nothing outside the search root.
        // Rejected outright rather than walked to "No files found": a
        // pattern can only name something UNDER the search root, and the
        // model should learn that instead of concluding the file is absent.
        // Wildcard forms too -- `/etc/*` or `../*.cpp` can never match a
        // walk-relative path, so they would come back as a confident
        // negative. The rejected pattern is deliberately not echoed.
        const std::filesystem::path pattern_path(pattern);
        if (pattern_path.is_absolute()) {
            return Error("pattern must be relative to the search root");
        }
        for (const auto& component : pattern_path) {
            if (component == "..") {
                return Error("pattern must not traverse out of the search root");
            }
        }
        // Gitignore's anchoring, as grep's glob: a pattern without `/` names a
        // basename at any depth; one with `/` is anchored at the search root,
        // and a leading `./` only anchors (`./*.md`: the top level). The same
        // rule in both tools: a model that carried one habit across got an
        // empty or partial result. A trailing `/` means "directories only",
        // as in gitignore, and does not anchor (`src/` is any directory named
        // src).
        std::string glob = pattern;
        bool dir_only = false;
        while (glob.size() > 1 && glob.back() == '/') {
            glob.pop_back();
            dir_only = true;
        }
        const bool anchored = glob.find('/') != std::string::npos;
        while (glob.starts_with("./")) glob.erase(0, 2);
        std::string literal;
        if (anchored && IsLiteralGlob(glob)) {
            // `./src/x` and `src/x/` name the same path the walker spells
            // `src/x`.
            literal = std::filesystem::path(glob).lexically_normal().generic_string();
            while (!literal.empty() && literal.back() == '/') literal.pop_back();
            glob = literal;
        }

        // A pattern that cannot be translated is a tool error, unlike in
        // gitignore where one bad line must not void a whole file.
        const auto regex_source = GlobToRegex(glob, GlobFlags::kBraceAlternation);
        if (!regex_source) return Error("invalid glob pattern: " + pattern);
        re2::RE2::Options regex_options;
        regex_options.set_log_errors(false);  // the error goes to the model
        const re2::RE2 matcher(anchored ? "^" + *regex_source + "$" : "^(?:.*/)?" + *regex_source + "$",
                               regex_options);
        if (!matcher.ok()) return Error("invalid glob pattern: " + pattern);

        WalkOptions options;
        options.timeout = std::chrono::steady_clock::duration{
            std::chrono::milliseconds(S().glob_timeout_ms)};
        options.is_cancelled = ctx.is_cancelled;
        // No max_file_bytes: the walker only stats files; content is never
        // read, so size cannot bound memory here.
        // A `path` scoped to a subdirectory must still honor the project
        // root's .gitignore, or `glob(path="packages/x")` returns hits inside
        // `packages/x/build/` that a root-level search would have excluded.
        options.boundary_root = ctx.project_root;
        if (!literal.empty()) {
            // The literal itself, or a directory on the way to it.
            options.admit = [&literal](std::string_view rel) {
                return rel == literal || (literal.size() > rel.size() &&
                                          std::string_view(literal).starts_with(rel) &&
                                          literal[rel.size()] == '/');
            };
        }

        // The newest `head_limit` matches, kept in a bounded heap while the
        // WHOLE tree is walked: memory is O(head_limit) however many files
        // match, the total is an exact count, and "newest" means newest of
        // everything. (The old shape stopped the walk at glob_max_results
        // matches in name order and sorted only those, so its "newest" were
        // the newest of an alphabetical prefix.) Ordering: mtime descending
        // -- "what did I just change" is the dominant glob intent -- ties by
        // rel path, so equal-mtime output is deterministic.
        const auto newer = [](const MatchedPath& a, const MatchedPath& b) {
            if (a.mtime_ns != b.mtime_ns) return a.mtime_ns > b.mtime_ns;
            return a.rel_path < b.rel_path;
        };
        std::vector<MatchedPath> kept;  // a heap under `newer`: front() is the OLDEST kept
        kept.reserve(static_cast<std::size_t>(head_limit));
        int total = 0;
        int withheld = 0;
        const auto stats = WalkTree(
            resolved.absolute_path, options, [&](const WalkEntry& entry) {
                if (dir_only && !entry.is_dir) return true;
                if (!re2::RE2::FullMatch(re2::StringPiece(entry.rel_path.data(), entry.rel_path.size()), matcher)) return true;
                // The operator's per-path rules for glob, applied to each
                // listed path (the gate itself resolved only the walk root).
                // A directory is withheld as a row; the walk still descends,
                // and its files answer to the rules on their own.
                if (ctx.path_permitted && !ctx.path_permitted(entry.absolute_path)) {
                    withheld += 1;
                    return true;
                }
                total += 1;
                // A directory sorts by its own mtime like a file: the
                // description promises newest first, and a directory created
                // a second ago must not trail a file from last year.
                MatchedPath m{entry.rel_path, entry.is_dir, entry.mtime_ns};
                if (static_cast<int>(kept.size()) < head_limit) {
                    kept.push_back(std::move(m));
                    std::push_heap(kept.begin(), kept.end(), newer);
                } else if (newer(m, kept.front())) {
                    std::pop_heap(kept.begin(), kept.end(), newer);
                    kept.back() = std::move(m);
                    std::push_heap(kept.begin(), kept.end(), newer);
                }
                return true;
            });

        // Early stops and skips, in the order the non-empty footer uses.
        std::vector<std::string> notes;
        if (stats.timed_out) {
            notes.push_back("stopped early: timeout -- results are partial; narrow `path` or "
                            "`pattern`, do not rerun unchanged");
        }
        if (stats.cancelled) notes.push_back("stopped early: cancelled");
        if (stats.skipped_entries > 0) {
            notes.push_back(std::to_string(stats.skipped_entries) +
                            " director(y entries) skipped: over the per-directory cap");
        }
        if (stats.skipped_deep > 0) {
            notes.push_back(std::to_string(stats.skipped_deep) +
                            " director(ies) skipped: deeper than the walk depth cap");
        }
        if (withheld > 0) {
            notes.push_back(std::to_string(withheld) + " path(s) withheld by permission rules");
        }
        // An unreadable directory hides everything below it: without this
        // note "No files found" (or a total) reads as covering a tree part
        // of which was never listed.
        if (stats.skipped_errors > 0) {
            notes.push_back(std::to_string(stats.skipped_errors) +
                            " file(s)/director(ies) could not be read and were skipped");
        }

        if (kept.empty()) {
            // A walker stat explaining an empty result is far more honest
            // than a flat "No files found", which reads as a confident
            // negative even when the walk actually timed out, was cancelled,
            // or skipped entries it never got to enumerate.
            std::string out = "No files found";
            for (const auto& note : notes) out += " (" + note + ")";
            return ToolResult{false, out};
        }

        std::sort(kept.begin(), kept.end(), newer);
        std::string out;
        for (const auto& match : kept) {
            out += path_prefix + match.rel_path;
            if (match.is_dir) out += '/';
            out += '\n';
        }

        // A walk that stopped early saw only part of the tree: the total is
        // a lower bound and "newest" is newest-of-what-was-seen, and the
        // footer says so -- a partial result presented as complete is the
        // one failure mode worse than a truncation.
        const bool partial = stats.timed_out || stats.cancelled;
        if (total > static_cast<int>(kept.size())) {
            // glob has no offset: the footer names the levers that do exist,
            // or the model reruns the same call hoping for the next page.
            // Raising head_limit is one only while it is under the cap.
            const bool can_raise = head_limit < S().glob_max_results;
            out += "(" + std::string(partial ? "at least " : "") + std::to_string(total) +
                   " total; showing newest " + std::to_string(kept.size()) +
                   ". No paging: narrow pattern or path" +
                   (can_raise ? ", or raise head_limit up to the cap" : "") + ".)\n";
        }
        if (clamped) {
            // The cap's value, never its setting name: the model can lower
            // head_limit, not edit plugins.d.
            out += "(head_limit clipped to the maximum of " +
                   std::to_string(S().glob_max_results) + " results)\n";
        }
        for (const auto& note : notes) out += "(" + note + ")\n";
        return ToolResult{false, out};
    }

private:
    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    SearchSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<SearchSettings>> live_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeGlobTool(LiveSearchSettings live) {
    return std::make_unique<GlobTool>(std::move(live));
}
std::unique_ptr<tools::Tool> MakeGlobTool(SearchSettings settings) {
    return MakeGlobTool(std::make_shared<common::LiveValue<SearchSettings>>(std::move(settings)));
}
}  // namespace minimal::tools_search
