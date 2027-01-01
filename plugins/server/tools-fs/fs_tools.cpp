#include "fs_tools.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "minimal/tools/arguments.hpp"
#include "file_editor.hpp"
#include "line_diff.hpp"
#include "policy.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/path_confinement.hpp"

namespace minimal::tools_fs {
namespace {

using tools::CheckArguments;
using tools::ConfineResult;
using tools::IntegerArgument;
using tools::PermissionDisclosure;
using tools::ToolContext;
using tools::ToolResult;
using tools::ToolSpec;

ToolResult Error(std::string message) { return ToolResult{true, std::move(message)}; }

nlohmann::json StringProperty(const char* description) {
    return nlohmann::json{{"type", "string"}, {"description", description}};
}

// confine() does not refuse a path outside the project: the executor's
// out_of_workdir check decides it, so the model is told it may be asked or
// refused rather than that such paths do not exist.
constexpr const char* kPathDescription =
    "File path, relative to the project root, or absolute. A path outside the project needs "
    "permission and may be refused.";

// Resolves the model-supplied path for OPERATION. ToolExecutor has already
// resolved it once to CLASSIFY permission -- different question, and a tool must
// not operate on a path it did not itself resolve. Runs after CheckArguments,
// so `path` is a string.
ConfineResult ResolveForUse(const ToolContext& ctx, const nlohmann::json& input, bool must_exist,
                             std::string& error_out) {
    ConfineResult resolved =
        tools::confine(ctx.project_root, input.at("path").get<std::string>(), must_exist);
    if (!resolved.ok) error_out = resolved.error;
    return resolved;
}

std::optional<std::string> ExtractPathField(const nlohmann::json& input) {
    if (!input.contains("path") || !input.at("path").is_string()) return std::nullopt;
    return input.at("path").get<std::string>();
}

// Display payloads name the path AS THE MODEL TYPED IT (project-relative, as
// a rule), not the canonical absolute one: it is a header for a human.
std::string DisplayPath(const nlohmann::json& input) { return ExtractPathField(input).value_or(""); }

// A `file` display payload for a read window. Null for a binary file or an
// empty window -- the text already says what happened there.
nlohmann::json FileDisplay(const nlohmann::json& input, const tools::FileWindow& window) {
    if (window.is_binary || window.lines.empty()) return nullptr;
    return {{"kind", "file"},           {"path", DisplayPath(input)},
            {"start_line", window.start_line}, {"end_line", window.end_line},
            {"total_lines", window.total_lines}, {"truncated", window.truncated},
            {"lines", window.lines}};
}

// A `diff` payload for a whole-file write: against the previous content when
// the file existed and was readable, as an all-added hunk when it is new.
nlohmann::json WriteDisplay(const nlohmann::json& input, const std::optional<std::string>& previous,
                            std::string_view content, bool created) {
    if (!created && !previous) return nullptr;
    // Not value_or(""): that copies the whole previous file for a view.
    return DiffDisplay(DisplayPath(input), previous ? std::string_view(*previous) : "", content,
                       created);
}

// `write` makes the directories the file needs, so the model never has to
// detour through bash just to `mkdir -p`. The path is already confined
// (canonicalized, no ".." surviving), so the directories are made
// exactly where the permission check judged the file to be: in the project,
// or at an outside path the operator approved. Core write_file keeps its
// refusal -- this is a tool-layer behavior, not a primitive one.
ToolResult CreateParents(const std::filesystem::path& absolute_path) {
    const auto parent = absolute_path.parent_path();
    if (parent.empty()) return ToolResult{false, ""};
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) return ToolResult{true, "cannot create parent directory " + parent.string() + ": " +
                                        ec.message()};
    return ToolResult{false, ""};
}

// A write's or edit's text for the permission prompt: each line prefixed
// (`+ ` added, `- ` removed), at most kPermissionPreviewMaxLines lines and
// kPermissionPreviewMaxBytes bytes over every Add, and a footer saying how
// much was left out (a cut line, omitted lines). Bytes too: the model's content is not size-checked before
// the prompt, and one minified line of megabytes was copied whole into the
// modal. Counted across calls: edit's old_str filling the cap used to leave
// new_str shown not at all, under a second footer.
class Preview {
public:
    // `max_lines` / `max_bytes`: this text's share of the line and byte caps.
    void Add(std::string_view text, std::string_view prefix,
             std::size_t max_lines = kPermissionPreviewMaxLines,
             std::size_t max_bytes = kPermissionPreviewMaxBytes) {
        const std::size_t line_cap = std::min(kPermissionPreviewMaxLines, shown_ + max_lines);
        const std::size_t byte_cap = std::min(kPermissionPreviewMaxBytes, out_.size() + max_bytes);
        std::size_t start = 0;
        while (start < text.size()) {
            const std::size_t newline = text.find('\n', start);
            const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
            const std::string_view line = text.substr(start, end - start);
            const std::size_t room = byte_cap - std::min(byte_cap, out_.size());
            if (shown_ < line_cap && room > prefix.size() + 1) {
                out_ += prefix;
                const std::size_t fits = room - prefix.size() - 1;
                if (line.size() <= fits) {
                    out_ += line;
                } else {
                    out_.append(line.substr(0, common::Utf8FloorToBoundary(line, fits)));
                    cut_ = true;
                }
                out_ += '\n';
                ++shown_;
            } else {
                ++omitted_;
            }
            if (newline == std::string_view::npos) break;
            start = newline + 1;
        }
    }

    std::string Finish() && {
        if (cut_) out_ += "… cut at the preview's size limit\n";
        if (omitted_ > 0) {
            out_ += "… " + std::to_string(omitted_) +
                    (omitted_ == 1 ? " more line\n" : " more lines\n");
        }
        return std::move(out_);
    }

private:
    std::string out_;
    std::size_t shown_ = 0;
    std::size_t omitted_ = 0;
    bool cut_ = false;
};

std::string_view StringField(const nlohmann::json& input, const char* key) {
    const auto it = input.find(key);
    return it != input.end() && it->is_string() ? std::string_view(it->get_ref<const std::string&>())
                                                : std::string_view();
}

// The Ask prompt shows the path AS THE MODEL TYPED it, but a symlink planted
// by an earlier round (or a ".." segment) hides where the operation actually
// lands: the operator would consent to a name, not a destination. When the
// resolution differs from the naive join, append it so the disclosure names
// the place too. Resolved through tools::confine -- the resolver execute()
// itself uses -- and compared against the LEXICALLY normalized join, so a
// cosmetic `./a` or `a//b` is not mistaken for a redirect.
std::string DisclosedPath(const ToolContext& ctx, const std::string& typed) {
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(ctx.project_root, ec);
    if (ec) return typed;
    const auto resolved = tools::confine(ctx.project_root, typed, /*must_exist=*/false);
    if (!resolved.ok) return typed;
    auto direct = (root / std::filesystem::path(typed)).lexically_normal();
    if (!direct.has_filename() && direct.has_parent_path()) direct = direct.parent_path();
    if (resolved.absolute_path == direct) return typed;
    return typed + " (resolves to " + resolved.absolute_path.string() + ")";
}

// The one grant file edits offer: every write/edit of a file INSIDE the
// project, for the run (every session of the unit). Blanket like a bash
// grant, and worded so.
// Never offered -- so that call always prompts -- for a path outside the
// project (an empty offer list can never satisfy the grant conjunction) or
// inside a .git/: a hook or config written there runs code on the next git
// call, which is not "editing the project". Any .git along the path -- a
// nested repository's runs its hooks too -- and in any case, since a
// case-insensitive file system (macOS by default) opens `.GIT/hooks` as
// `.git/hooks`. The key embeds the canonical root, so a grant copied to a
// subagent of the same project still applies.
bool IsGitDirName(const std::filesystem::path& component) {
    const std::string name = component.string();
    static constexpr std::string_view kGit = ".git";
    return name.size() == kGit.size() &&
           std::equal(name.begin(), name.end(), kGit.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == b;
           });
}

std::optional<tools::GrantOffer> ProjectEditGrant(const ToolContext& ctx, const std::string& typed) {
    const ConfineResult resolved = tools::confine(ctx.project_root, typed, /*must_exist=*/false);
    if (!resolved.ok || resolved.outside_project_root) return std::nullopt;
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(ctx.project_root, ec);
    if (ec) return std::nullopt;
    const std::filesystem::path relative = resolved.absolute_path.lexically_relative(root);
    if (relative.empty() || std::any_of(relative.begin(), relative.end(), IsGitDirName)) {
        return std::nullopt;
    }
    return tools::GrantOffer{"file_write:" + root.string(),
                             "edits to any file in " + root.string() + " (write, edit)"};
}

// write replaces an existing file whole, so its prompt must not say
// "creates" then: the operator would approve a new file and lose an old one.
// Checked where the call will land (confined, symlinks resolved); when that
// cannot be told, both are named.
std::string WriteNote(const ToolContext& ctx, const std::string& typed) {
    const ConfineResult resolved = tools::confine(ctx.project_root, typed, /*must_exist=*/false);
    std::error_code ec;
    const bool exists = resolved.ok && std::filesystem::exists(resolved.absolute_path, ec);
    if (!resolved.ok || ec) return " -- creates or overwrites this file";
    return exists ? " -- overwrites this file" : " -- creates this file";
}

// THE MODEL-INPUT ALLOCATION CEILING for read windows. "Memory proportional
// to `limit`, not file size" is hollow when `limit` is model-controlled:
// `{"limit": 0}` meant the WHOLE FILE, and a 10 GB log was an OOM on the
// session worker. An offset past int or a negative limit is the model's
// mistake to see, not a silent wrap; any other limit is clamped to
// `read.max_lines` -- `limit: 0` included, whose "whole file" reading was
// exactly the unbounded case -- and a clamp that cut lines off is
// disclosed: the model must know the window it ASKED for was clipped.
// `raw_limit` nullopt = the model named no window; the default applies, also
// under the ceiling, and nothing the model asked for was cut, so there is no
// clip notice (the truncation footer still says how to page on).
ToolResult ReadWindowResult(const nlohmann::json& input, const std::filesystem::path& path,
                            std::int64_t raw_offset, std::optional<std::int64_t> raw_limit,
                            const FsSettings& settings) {
    if (raw_offset < 1 || raw_offset > std::numeric_limits<int>::max()) {
        return Error("offset must be a line number between 1 and " +
                     std::to_string(std::numeric_limits<int>::max()));
    }
    if (raw_limit && *raw_limit < 0) return Error("limit must not be negative");
    int limit = std::min(settings.read_default_limit_lines, settings.read_max_lines);
    bool clamped = false;
    if (raw_limit) {
        if (*raw_limit == 0 || *raw_limit > settings.read_max_lines) {
            limit = settings.read_max_lines;
            clamped = true;
        } else {
            limit = static_cast<int>(*raw_limit);
        }
    }

    auto window = tools::read_window(path, static_cast<int>(raw_offset), limit,
                                     settings.read_max_line_length);
    if (!window.ok) return Error(window.error);
    // Clipped only when the ceiling actually cut lines off: `limit: 0` on a
    // short file asked for the rest and got it, and a clip notice there sent
    // the model paging past the end. Taken before the byte budget below sets
    // `truncated` for its own reason.
    clamped = clamped && window.truncated;
    // The byte budget: lines x line length alone allows megabytes (2000 lines
    // of a minified bundle), far more context than one read should take.
    // Stopped at a whole line, never mid-line; at least one line is kept, so
    // paging always makes progress.
    bool budget_hit = false;
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < window.lines.size(); ++i) {
        // As RenderWindow prints it: number, tab, line, newline.
        bytes += std::to_string(window.start_line + static_cast<int>(i)).size() +
                 window.lines[i].size() + 2;
        if (i > 0 && static_cast<std::int64_t>(bytes) > settings.read_max_bytes) {
            window.lines.resize(i);
            window.end_line = window.start_line + static_cast<int>(i) - 1;
            window.truncated = true;
            budget_hit = true;
            break;
        }
    }
    // One footer, whatever cut the window: why it ended where it did, and
    // the call that continues. Never advice to change `limit` -- a smaller
    // one returns fewer lines from the same start, never the rest, and a
    // model told so re-read the same window over and over.
    std::string reason;
    if (clamped) reason = "at most " + std::to_string(settings.read_max_lines) + " lines per read";
    if (budget_hit) {
        reason += std::string(reason.empty() ? "" : ", and ") +
                  "this read stopped at its size limit";
    }
    return ToolResult{.content_text = RenderWindow(window, reason),
                      .display = FileDisplay(input, window)};
}

// The whole-file write. The ceiling is edit_max_editable_file_bytes, not a
// separate knob: an uncapped write is just edit-with-larger-blast-radius --
// the model hands over megabytes and the whole payload sits in memory twice
// (input JSON plus the string) before a single byte lands. Checked BEFORE
// CreateParents: a rejected write must not leave empty directory debris
// behind it (`new/deep/dir` created, then refused). The error does not point
// at bash: that would route the write around this tool's permission prompt
// and diff, and edit is bounded by the same ceiling, so splitting is the
// honest step.
ToolResult WriteWholeFile(const nlohmann::json& input, const std::filesystem::path& path,
                          const std::string& content, const FsSettings& settings) {
    if (static_cast<std::int64_t>(content.size()) > settings.edit_max_editable_file_bytes) {
        return Error("content is " + std::to_string(content.size()) +
                     " bytes, over the " + std::to_string(settings.edit_max_editable_file_bytes) +
                     "-byte limit on files write and edit handle; split the content across "
                     "smaller files");
    }
    const auto parents = CreateParents(path);
    if (parents.is_error) return Error(parents.content_text);

    const auto previous = FileEditor::ReadForDiff(path, settings.edit_max_editable_file_bytes);
    const auto outcome = common::write_file(path, content);
    if (!outcome.ok) return Error(outcome.error);
    return ToolResult{false,
                      std::string(outcome.created ? "Created" : "Wrote") + " " +
                          DisplayPath(input) + " (" + std::to_string(outcome.bytes_written) +
                          " bytes)",
                      WriteDisplay(input, previous, content, outcome.created)};
}

// --- read -------------------------------------------------------------------

class ReadTool : public tools::Tool {
public:
    explicit ReadTool(std::shared_ptr<const common::LiveValue<FsSettings>> live) : live_(std::move(live)) {
        spec_.name = "read";
        spec_.definition.name = spec_.name;
        // The markers quoted from file_access itself: a paraphrase the model
        // matched literally once failed to strip the real one.
        spec_.definition.description =
            "Read a window of lines from a text file. Each line is `<number><TAB><text>`; the "
            "number and tab are not file content -- strip them before using text in {tool:edit}. "
            "A line over the length cap ends with `" + tools::LineTruncatedMarker() +
            "`, and a line cut at a NUL byte with `" + tools::NulTruncatedMarker() +
            "`; neither marker is file content. If the file is longer than the window, the "
            "footer gives the total and the offset to continue from. Without `offset`, a read "
            "starts at line 1.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", StringProperty(kPathDescription)},
              {"offset",
               {{"type", "integer"},
                {"description", "Line to start from, 1-based. Omitted: line 1. To continue a read "
                                "that was cut off, pass the offset its footer gives."}}},
              {"limit",
               {{"type", "integer"},
                {"description", "Maximum lines to return. Omitted: a default window. 0, or more "
                                "than one read allows, reads the most one read allows, and the "
                                "result says so when that cut the read short. A size limit can "
                                "stop the read sooner; the result says that too."}}}}},
            {"required", nlohmann::json::array({"path"})},
            {"additionalProperties", false}};
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        return ExtractPathField(input);
    }

    // The tool row's one-liner: the path as typed, and where the window starts.
    std::string Summary(const nlohmann::json& input) const override {
        std::string summary = DisplayPath(input);
        if (const auto it = input.find("offset"); it != input.end() && it->is_number_integer()) {
            summary += " from line " + std::to_string(IntegerArgument(*it));
        }
        return summary;
    }

    // The base default (spec().name -- the bare word "read") disclosed
    // NOTHING about the target: the permission prompt asked the user to
    // authorize reading a file without saying which one, though the very
    // next transcript row (post-approval) named it. Named here instead, at
    // the moment that actually matters.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        const auto path = ExtractPathField(input);
        if (!path) {
            disclosure.summary = "read: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        disclosure.summary = "read: " + DisclosedPath(ctx, *path);
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        // Types checked before any value() below: nlohmann's value() throws
        // type_error when the key is present with the wrong type, and the
        // MODEL writes this input -- `{"offset": "1"}` is an ordinary mistake,
        // not a bug to escape through.
        if (auto problems = CheckArguments(spec_.name, spec_.definition.input_schema, input);
            !problems.empty()) {
            return Error(std::move(problems));
        }
        std::string error;
        const auto resolved = ResolveForUse(ctx, input, /*must_exist=*/true, error);
        if (!error.empty()) return Error(error);

        std::optional<std::int64_t> limit;
        if (input.contains("limit")) limit = IntegerArgument(input.at("limit"));
        const std::int64_t offset =
            input.contains("offset") ? IntegerArgument(input.at("offset")) : 1;
        return ReadWindowResult(input, resolved.absolute_path, offset, limit, S());
    }

private:
    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    FsSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<FsSettings>> live_;
};

// --- write ------------------------------------------------------------------

class WriteTool : public tools::Tool {
public:
    explicit WriteTool(std::shared_ptr<const common::LiveValue<FsSettings>> live) : live_(std::move(live)) {
        spec_.name = "write";
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Create or overwrite a file with the given content; missing parent directories "
            "are created. Returns whether it created or overwrote the file, and the bytes "
            "written. For changing part of an existing file, use {tool:edit}.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", StringProperty(kPathDescription)},
              {"content", StringProperty("Full file content")}}},
            {"required", nlohmann::json::array({"path", "content"})},
            {"additionalProperties", false}};
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    // The default (true) assumes independent calls touch independent state;
    // write reads the whole file, applies the model's change, then writes
    // the whole file back with no lock in between, so two calls against the
    // SAME path in one turn race: both load the pre-write content, and
    // whichever atomic rename lands second silently discards the other's
    // change while both report success. See tools-bash's own parallel_safe
    // comment for the shape of this contract.
    bool parallel_safe() const override { return false; }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        return ExtractPathField(input);
    }

    // The tool row's one-liner, the path as typed -- what a denied or failed
    // call's row shows, having no diff to.
    std::string Summary(const nlohmann::json& input) const override { return DisplayPath(input); }

    // See ReadTool::Disclose: the base default named only the tool, never
    // the file this MUTATES -- the least informative case for the tool
    // category with the most consequence.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        const auto path = ExtractPathField(input);
        if (!path) {
            disclosure.summary = "write: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        std::string size_note;
        if (const auto it = input.find("content"); it != input.end() && it->is_string()) {
            size_note = " (" + std::to_string(it->get_ref<const std::string&>().size()) + " bytes)";
        }
        disclosure.summary = "write: " + DisclosedPath(ctx, *path) + size_note + WriteNote(ctx, *path);
        Preview preview;
        preview.Add(StringField(input, "content"), "+ ");
        disclosure.preview = std::move(preview).Finish();
        if (auto grant = ProjectEditGrant(ctx, *path)) disclosure.grants.push_back(std::move(*grant));
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        if (auto problems = CheckArguments(spec_.name, spec_.definition.input_schema, input);
            !problems.empty()) {
            return Error(std::move(problems));
        }
        std::string error;
        // must_exist=false: writing a new file is the common case.
        const auto resolved = ResolveForUse(ctx, input, /*must_exist=*/false, error);
        if (!error.empty()) return Error(error);

        return WriteWholeFile(input, resolved.absolute_path,
                              input.at("content").get_ref<const std::string&>(), S());
    }

private:
    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    FsSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<FsSettings>> live_;
};

// --- edit -------------------------------------------------------------------

// One operation with one fixed schema, every field it needs required. The
// tool used to take a `command` (view, create, str_replace, insert), each
// with its own fields, and JSON Schema could require only `command` and
// `path`: weak models mixed the field sets, and under constrained decoding a
// model legally omitted new_str and retried the same failing call until the
// repetition guard stopped the turn. Viewing is `read`, creating is `write`,
// and inserting is a replace anchored on the neighbouring text.
class EditTool : public tools::Tool {
public:
    explicit EditTool(std::shared_ptr<const common::LiveValue<FsSettings>> live) : live_(std::move(live)) {
        spec_.name = "edit";
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            "Replace old_str with new_str in an existing file. If old_str is not found, or occurs "
            "more than once without replace_all, the call fails and the file is unchanged. To "
            "insert, set old_str to the line(s) beside the insertion point and repeat them in "
            "new_str with the new lines. For a new file or a full rewrite, use {tool:write}.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", StringProperty(kPathDescription)},
              {"old_str", StringProperty("Text to replace, exactly as in the file, without the "
                                         "`<number><TAB>` prefixes {tool:read} shows; not empty")},
              {"new_str", StringProperty("Replacement text; \"\" deletes old_str")},
              {"replace_all",
               {{"type", "boolean"},
                {"description", "Replace every occurrence instead of exactly one (default "
                                "false)"}}}}},
            {"required", nlohmann::json::array({"path", "old_str", "new_str"})},
            {"additionalProperties", false}};
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    // Same race as WriteTool (see its comment): an edit is also
    // read-modify-write over the whole file with no lock, so two edit calls
    // against the same path in one turn can silently lose one of them.
    bool parallel_safe() const override { return false; }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        return ExtractPathField(input);
    }

    // The tool row's one-liner, the path as typed -- what a denied or failed
    // call's row shows, having no diff to.
    std::string Summary(const nlohmann::json& input) const override { return DisplayPath(input); }

    // See ReadTool::Disclose. The preview is the change itself: old_str as
    // removed lines, new_str as added ones.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        const auto path = ExtractPathField(input);
        if (!path) {
            disclosure.summary = "edit: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        const auto replace_all = input.find("replace_all");
        const bool all = replace_all != input.end() && replace_all->is_boolean() &&
                         replace_all->get<bool>();
        disclosure.summary = "edit: " + DisclosedPath(ctx, *path) +
                             (all ? " -- replaces every occurrence of text in this file"
                                  : " -- replaces text in this file");
        // new_str keeps at least half the lines: a long old_str took them
        // all, and the operator approved a replacement never shown.
        const std::string_view old_str = StringField(input, "old_str");
        const std::string_view new_str = StringField(input, "new_str");
        const std::size_t new_lines = static_cast<std::size_t>(
            std::count(new_str.begin(), new_str.end(), '\n') +
            (!new_str.empty() && new_str.back() != '\n' ? 1 : 0));
        // new_str keeps up to half of each cap: the replacement is what the
        // operator most needs to see. A shown line costs its prefix and
        // newline besides its text.
        constexpr std::string_view kRemoved = "- ";
        constexpr std::string_view kAdded = "+ ";
        const std::size_t new_bytes = new_str.size() + new_lines * (kAdded.size() + 1);
        Preview preview;
        preview.Add(old_str, kRemoved,
                    kPermissionPreviewMaxLines -
                        std::min(new_lines, kPermissionPreviewMaxLines / 2),
                    kPermissionPreviewMaxBytes -
                        std::min(new_bytes, kPermissionPreviewMaxBytes / 2));
        preview.Add(new_str, kAdded);
        disclosure.preview = std::move(preview).Finish();
        if (auto grant = ProjectEditGrant(ctx, *path)) disclosure.grants.push_back(std::move(*grant));
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        if (auto problems = CheckArguments(spec_.name, spec_.definition.input_schema, input,
                                           {{"new_str", "use \"\" to delete old_str"}});
            !problems.empty()) {
            return Error(std::move(problems));
        }
        std::string error;
        const auto resolved = ResolveForUse(ctx, input, /*must_exist=*/true, error);
        if (!error.empty()) return Error(error);

        const bool replace_all = input.value("replace_all", false);
        const auto outcome = FileEditor::Replace(
            resolved.absolute_path, input.at("old_str").get_ref<const std::string&>(),
            input.at("new_str").get_ref<const std::string&>(), replace_all,
            S().edit_max_editable_file_bytes);
        if (!outcome.ok) return Error(outcome.error);
        return ToolResult{false, outcome.summary + " in " + DisplayPath(input),
                          DiffDisplay(DisplayPath(input), outcome.before, outcome.after, false)};
    }

private:
    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    FsSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<FsSettings>> live_;
};

}  // namespace

std::string RenderWindow(const tools::FileWindow& window, std::string_view reason) {
    if (window.lines.empty()) {
        return "[File has " + std::to_string(window.total_lines) +
                " line(s); the requested range is past the end.]";
    }

    std::ostringstream out;
    // int64: the increment after a window ending at INT_MAX must not overflow.
    std::int64_t line_number = window.start_line;
    for (const auto& line : window.lines) {
        out << line_number++ << '\t' << line << '\n';
    }

    // The pagination affordance has to be textual: the model sees only text, so
    // there is no structured channel to signal "there is more" through.
    if (window.truncated) {
        out << "\n[Lines " << window.start_line << "\u2013" << window.end_line << " of "
            << window.total_lines;
        if (!reason.empty()) out << "; " << reason;
        // int64: an end_line of INT_MAX must not wrap to a negative offset.
        out << ". Continue with offset=" << (static_cast<std::int64_t>(window.end_line) + 1)
            << ".]";
    }
    return out.str();
}

std::unique_ptr<tools::Tool> MakeReadTool(LiveFsSettings live) {
    return std::make_unique<ReadTool>(std::move(live));
}
std::unique_ptr<tools::Tool> MakeWriteTool(LiveFsSettings live) {
    return std::make_unique<WriteTool>(std::move(live));
}
std::unique_ptr<tools::Tool> MakeEditTool(LiveFsSettings live) {
    return std::make_unique<EditTool>(std::move(live));
}
std::unique_ptr<tools::Tool> MakeReadTool(FsSettings settings) {
    return MakeReadTool(std::make_shared<common::LiveValue<FsSettings>>(settings));
}
std::unique_ptr<tools::Tool> MakeWriteTool(FsSettings settings) {
    return MakeWriteTool(std::make_shared<common::LiveValue<FsSettings>>(settings));
}
std::unique_ptr<tools::Tool> MakeEditTool(FsSettings settings) {
    return MakeEditTool(std::make_shared<common::LiveValue<FsSettings>>(settings));
}

}  // namespace minimal::tools_fs
