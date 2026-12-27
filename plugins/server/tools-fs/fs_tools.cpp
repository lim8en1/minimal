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

#include "file_editor.hpp"
#include "line_diff.hpp"
#include "policy.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/tools/path_confinement.hpp"

namespace minimal::tools_fs {
namespace {

using tools::ConfineResult;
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
// not operate on a path it did not itself resolve.
ConfineResult ResolveForUse(const ToolContext& ctx, const nlohmann::json& input, bool must_exist,
                             std::string& error_out) {
    ConfineResult resolved;
    if (!input.contains("path") || !input.at("path").is_string()) {
        error_out = "missing required string field: path";
        return resolved;
    }
    resolved = tools::confine(ctx.project_root, input.at("path").get<std::string>(), must_exist);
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
    return DiffDisplay(DisplayPath(input), previous.value_or(""), content, created);
}

// `write` and `edit create` make the directories the file needs, so the model
// never has to detour through bash just to `mkdir -p`. The path is already
// confined (canonicalized, no ".." surviving), so the directories are made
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

// The Ask prompt shows the path AS THE MODEL TYPED it, but a symlink planted
// by an earlier round (or a ".." segment) hides where the operation actually
// lands: the operator would consent to a name, not a destination. When the
// resolution differs from the naive join, append it so the disclosure names
// the place too. Resolved through tools::confine -- the resolver execute()
// itself uses -- and compared against the LEXICALLY normalized join, so a
// cosmetic `./a` or `a//b` is not mistaken for a redirect.
// A write's or edit's text for the permission prompt: each line prefixed
// (`+ ` added, `- ` removed) into `out`, which stops at
// kPermissionPreviewMaxLines overall and says how much it left out.
void AppendPreviewLines(std::string& out, std::string_view text, std::string_view prefix) {
    if (text.empty()) return;
    std::size_t shown = static_cast<std::size_t>(std::count(out.begin(), out.end(), '\n'));
    std::size_t start = 0;
    std::size_t lines = 0;
    while (start <= text.size()) {
        const std::size_t newline = text.find('\n', start);
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        if (newline == std::string_view::npos && start == text.size()) break;   // trailing newline
        if (shown < kPermissionPreviewMaxLines) {
            out += prefix;
            out += text.substr(start, end - start);
            out += '\n';
            ++shown;
        } else {
            ++lines;
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1;
    }
    if (lines > 0) {
        out += "… " + std::to_string(lines) + (lines == 1 ? " more line\n" : " more lines\n");
    }
}

std::string StringField(const nlohmann::json& input, const char* key) {
    const auto it = input.find(key);
    return it != input.end() && it->is_string() ? it->get<std::string>() : std::string();
}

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

// The one session grant file edits offer: every write/edit of a file INSIDE
// the project, for this session. Blanket like a bash grant, and worded so.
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

// edit create replaces an existing file whole, so its prompt must not say
// "creates" then: the operator would approve a new file and lose an old one.
// Checked where the call will land (confined, symlinks resolved); when that
// cannot be told, both are named.
std::string CreateNote(const ToolContext& ctx, const std::string& typed) {
    const ConfineResult resolved = tools::confine(ctx.project_root, typed, /*must_exist=*/false);
    std::error_code ec;
    const bool exists = resolved.ok && std::filesystem::exists(resolved.absolute_path, ec);
    if (!resolved.ok || ec) return " -- creates or overwrites this file";
    return exists ? " -- overwrites this file" : " -- creates this file";
}

// THE MODEL-INPUT ALLOCATION CEILING for read windows, shared by read and
// edit's view. "Memory proportional to `limit`, not file size" is hollow when
// `limit` is model-controlled: `{"limit": 0}` meant the WHOLE FILE, and a
// 10 GB log was an OOM on the session worker. Everything the model sends is
// range-checked in int64 (an out-of-range value is the model's mistake to see,
// not a silent wrap), then clamped to `read.max_lines` -- `limit: 0` included,
// whose "whole file" reading was exactly the unbounded case -- and a clamp
// that cut lines off is disclosed: the model must know the window it ASKED
// for was clipped.
// `raw_limit` nullopt = the model named no window; the default applies, also
// under the ceiling, and nothing the model asked for was cut, so there is no
// clip notice (the truncation footer still says how to page on).
ToolResult ReadWindowResult(const nlohmann::json& input, const std::filesystem::path& path,
                            std::int64_t raw_offset, std::optional<std::int64_t> raw_limit,
                            PagingArgs paging, const FsSettings& settings) {
    if (raw_offset < 1 || raw_offset > std::numeric_limits<int>::max()) {
        return Error("offset must be a line number between 1 and " +
                     std::to_string(std::numeric_limits<int>::max()));
    }
    if (raw_limit && (*raw_limit < 0 || *raw_limit > std::numeric_limits<int>::max())) {
        return Error("limit is out of range");
    }
    int limit = std::min(settings.read_default_limit_lines, settings.read_max_lines);
    bool clamped = false;
    if (raw_limit) {
        limit = static_cast<int>(*raw_limit);
        if (limit == 0 || limit > settings.read_max_lines) {
            limit = settings.read_max_lines;
            clamped = true;
        }
    }

    auto window = tools::read_window(path, static_cast<int>(raw_offset), limit,
                                     settings.read_max_line_length);
    if (!window.ok) return Error(window.error);
    // Clipped only when the ceiling actually cut lines off: `limit: 0` and
    // `view_range [n, -1]` on a short file asked for the rest and got it, and
    // a clip notice there sent the model paging past the end. Taken before
    // the byte budget below sets `truncated` for its own reason.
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
    std::string text = RenderWindow(window, paging);
    if (budget_hit) {
        text += "\n[Stopped at the read byte budget (" + std::to_string(settings.read_max_bytes) +
                " bytes); " +
                (paging == PagingArgs::kOffsetLimit ? "pass a smaller limit, or the offset above"
                                                    : "pass a narrower view_range, or the one above") +
                " to continue.]";
    }
    if (clamped) {
        text += "\n[The requested window was clipped to the configured read ceiling (" +
                std::to_string(settings.read_max_lines) + " lines).]";
    }
    return ToolResult{false, std::move(text), FileDisplay(input, window)};
}

// `write` and `edit create` -- the two whole-file-write paths -- share one
// body, so the size ceiling, the parent creation and the diff payload cannot
// drift between them. The ceiling is edit_max_editable_file_bytes, not a
// separate knob: an uncapped write is just edit-with-larger-blast-radius --
// the model hands over megabytes and the whole payload sits in memory twice
// (input JSON plus the string) before a single byte lands. Checked BEFORE
// CreateParents: a rejected write must not leave empty directory debris
// behind it (`new/deep/dir` created, then refused). `field` names the input
// field in the error; `overwrite_verb` is what the result calls replacing an
// existing file. The error does not point at bash: that would route the
// write around this tool's permission prompt and diff, and edit's own
// commands are bounded by the same ceiling, so splitting is the honest step.
ToolResult WriteWholeFile(const nlohmann::json& input, const std::filesystem::path& path,
                          const std::string& content, const char* field,
                          const char* overwrite_verb, const FsSettings& settings) {
    if (static_cast<std::int64_t>(content.size()) > settings.edit_max_editable_file_bytes) {
        return Error(std::string(field) + " is " + std::to_string(content.size()) +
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
                      std::string(outcome.created ? "Created" : overwrite_verb) + " " +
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
            "footer gives the total and the offset to continue from.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", StringProperty(kPathDescription)},
              {"offset", {{"type", "integer"}, {"description", "1-based first line (default 1)"}}},
              {"limit",
               {{"type", "integer"},
                {"description", "Maximum lines to return. Omitted: a default applies. 0, or "
                                "more than the cap: the cap (the result says when it clipped). "
                                "Negative: an error. A byte budget can end the window sooner; "
                                "the footer then gives the offset to continue from."}}}}},
            {"required", nlohmann::json::array({"path"})}};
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
            summary += " from line " + std::to_string(it->get<std::int64_t>());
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
        std::string error;
        const auto resolved = ResolveForUse(ctx, input, /*must_exist=*/true, error);
        if (!error.empty()) return Error(error);

        // Checked, not value()d: nlohmann's value() throws type_error when the
        // key is present with the wrong type, and the MODEL writes this input --
        // `{"offset": "1"}` is an ordinary mistake, not a bug to escape through.
        // Same shape Insert() already uses.
        if (input.contains("offset") && !input.at("offset").is_number_integer()) {
            return Error("offset must be an integer");
        }
        if (input.contains("limit") && !input.at("limit").is_number_integer()) {
            return Error("limit must be an integer");
        }
        std::optional<std::int64_t> limit;
        if (input.contains("limit")) limit = input.at("limit").get<std::int64_t>();
        return ReadWindowResult(input, resolved.absolute_path,
                                input.value("offset", static_cast<std::int64_t>(1)), limit,
                                PagingArgs::kOffsetLimit, S());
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
            "are created. For changing part of an existing file, use {tool:edit}.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", StringProperty(kPathDescription)},
              {"content", StringProperty("Full file content")}}},
            {"required", nlohmann::json::array({"path", "content"})}};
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
            size_note = " (" + std::to_string(it->get<std::string>().size()) + " bytes)";
        }
        disclosure.summary =
            "write: " + DisclosedPath(ctx, *path) + size_note + " -- creates or overwrites this file";
        AppendPreviewLines(disclosure.preview, StringField(input, "content"), "+ ");
        if (auto grant = ProjectEditGrant(ctx, *path)) disclosure.grants.push_back(std::move(*grant));
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        std::string error;
        // must_exist=false: writing a new file is the common case.
        const auto resolved = ResolveForUse(ctx, input, /*must_exist=*/false, error);
        if (!error.empty()) return Error(error);

        if (!input.contains("content") || !input.at("content").is_string()) {
            return Error("missing required string field: content");
        }

        return WriteWholeFile(input, resolved.absolute_path, input.at("content").get<std::string>(),
                              "content", "Wrote", S());
    }

private:
    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    FsSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<FsSettings>> live_;
};

// --- edit -------------------------------------------------------------------

class EditTool : public tools::Tool {
public:
    explicit EditTool(std::shared_ptr<const common::LiveValue<FsSettings>> live) : live_(std::move(live)) {
        spec_.name = "edit";
        spec_.definition.name = spec_.name;
        // Each command needs a different set of fields, and JSON Schema's
        // `required` cannot say so per command: the description lists them,
        // and every field names its command. Weak models otherwise mix the
        // sets -- a str_replace with view_range and no new_str, retried
        // unchanged until the repetition guard stopped the turn.
        spec_.definition.description =
            "View or change one file. Set command and pass that command's fields:\n"
            "- view: view_range (optional). Shows lines in {tool:read}'s format.\n"
            "- create: file_text. Writes the whole file; OVERWRITES an existing one.\n"
            "- str_replace: old_str and new_str. Replaces old_str, which must occur exactly "
            "once, with new_str; new_str \"\" deletes it.\n"
            "- insert: insert_line and insert_text. Inserts the text as whole lines after "
            "that line.\n"
            "For plain reading prefer {tool:read}; for whole-file replacement prefer "
            "{tool:write}.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"command",
               {{"type", "string"},
                {"enum", nlohmann::json::array({"view", "create", "str_replace", "insert"})},
                {"description", "The operation; the tool description lists the fields each takes"}}},
              {"path", StringProperty(kPathDescription)},
              {"view_range",
               {{"type", "array"},
                {"items", {{"type", "integer"}}},
                {"description", "view only, optional: [start, end], 1-based inclusive; end -1 = to "
                                "the end of the file. A window wider than the read cap is "
                                "clipped to it (the result says so); end before start is an "
                                "error. Omitted: from line 1, a default window"}}},
              {"file_text", StringProperty("create only, required: the full file content")},
              {"old_str", StringProperty("str_replace only, required: the exact text to replace, "
                                         "without the `<number><TAB>` prefixes {tool:read} and view "
                                         "show; must not be empty and must occur exactly once in the file")},
              {"new_str", StringProperty("str_replace only, required: the replacement text; \"\" "
                                         "deletes old_str")},
              {"insert_line",
               {{"type", "integer"},
                {"description", "insert only, required: the line to insert after; 0 = before the "
                                "first line; past the last line is an error"}}},
              {"insert_text", StringProperty("insert only, required: the text to insert, as whole "
                                             "lines; a trailing newline is optional")}}},
            {"required", nlohmann::json::array({"command", "path"})}};
    }

    const ToolSpec& spec() const override { return spec_; }
    bool path_confinement_supported() const override { return true; }
    // Same race as WriteTool (see its comment): str_replace/insert are also
    // read-modify-write over the whole file with no lock, so two edit calls
    // against the same path in one turn can silently lose one of them.
    bool parallel_safe() const override { return false; }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        return ExtractPathField(input);
    }

    // The tool row's one-liner, the path as typed -- what a denied or failed
    // call's row shows, having no diff to.
    std::string Summary(const nlohmann::json& input) const override { return DisplayPath(input); }

    // `view` reads; the rest mutate. Routing `view` to read's rule means
    // viewing a file never raises a write prompt, which is the same trick that
    // keeps Read cheap.
    std::optional<std::string> rule_key_for(const nlohmann::json& input) const override {
        // CommandOf never throws: this runs during permission resolution,
        // ahead of any validation execute() could do. A non-string command
        // falls through to edit's own rule, which is the safe direction anyway.
        if (CommandOf(input) == "view") return std::string("read");
        return std::nullopt;
    }

    // See ReadTool::Disclose. `command` is named alongside the path: "edit"
    // alone doesn't say whether this views, creates, or overwrites part of a
    // file, and those are different questions to authorize.
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override {
        PermissionDisclosure disclosure;
        const auto path = ExtractPathField(input);
        const auto command = CommandOf(input);
        if (!path || command.empty()) {
            disclosure.summary = "edit: <invalid input>";
            disclosure.complete = false;
            return disclosure;
        }
        std::string note;
        if (command == "create") note = CreateNote(ctx, *path);
        else if (command == "str_replace") note = " -- replaces text in this file";
        else if (command == "insert") note = " -- inserts text into this file";
        disclosure.summary = "edit (" + command + "): " + DisclosedPath(ctx, *path) + note;
        if (command == "create") {
            AppendPreviewLines(disclosure.preview, StringField(input, "file_text"), "+ ");
        } else if (command == "str_replace") {
            AppendPreviewLines(disclosure.preview, StringField(input, "old_str"), "- ");
            AppendPreviewLines(disclosure.preview, StringField(input, "new_str"), "+ ");
        } else if (command == "insert") {
            AppendPreviewLines(disclosure.preview, StringField(input, "insert_text"), "+ ");
        }
        if (command != "view") {
            if (auto grant = ProjectEditGrant(ctx, *path)) {
                disclosure.grants.push_back(std::move(*grant));
            }
        }
        return disclosure;
    }

    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override {
        if (input.contains("command") && !input.at("command").is_string()) {
            return Error("command must be a string");
        }
        const auto command = CommandOf(input);
        if (command.empty()) return Error("missing required string field: command");

        const bool must_exist = (command != "create");
        std::string error;
        const auto resolved = ResolveForUse(ctx, input, must_exist, error);
        if (!error.empty()) return Error(error);

        if (command == "view") return View(input, resolved.absolute_path);
        if (command == "create") return Create(input, resolved.absolute_path);
        if (command == "str_replace") return StrReplace(input, resolved.absolute_path);
        if (command == "insert") return Insert(input, resolved.absolute_path);
        return Error("unknown command: " + command);
    }

private:
    // The command name, or empty when absent or not a string. Never throws --
    // rule_key_for() reads it before execute() has had a chance to validate.
    static std::string CommandOf(const nlohmann::json& input) {
        const auto it = input.find("command");
        if (it == input.end() || !it->is_string()) return {};
        return it->get<std::string>();
    }

    ToolResult View(const nlohmann::json& input, const std::filesystem::path& path) {
        std::int64_t raw_offset = 1;
        std::optional<std::int64_t> raw_limit;
        if (auto it = input.find("view_range"); it != input.end()) {
            // The SHAPE is checked too, not just the elements: a non-array or
            // wrong-length view_range used to be silently ignored, and the
            // model read the default window believing it had controlled the
            // range. A malformed range is the model's mistake to see and
            // correct. The arithmetic is int64: `end - offset + 1` in int was
            // signed-overflow UB for far-apart values, and the wrapped
            // negative landed in read_window as "unlimited".
            if (!it->is_array() || it->size() != 2 || !(*it)[0].is_number_integer() ||
                !(*it)[1].is_number_integer()) {
                return Error("view_range must be an array of exactly two integers [start, end]");
            }
            raw_offset = (*it)[0].get<std::int64_t>();
            const std::int64_t end = (*it)[1].get<std::int64_t>();
            // Bounded to int range BEFORE the subtraction below, not after:
            // ReadWindowResult rejects an out-of-[1, INT_MAX] offset anyway,
            // but it never sees raw_limit until AFTER `end - raw_offset + 1`
            // has already run. [start, end] = [INT64_MIN, INT64_MAX] passed
            // the old `end < raw_offset` check and then overflowed that
            // subtraction (UB). Checking both endpoints here first means the
            // difference below can never exceed 2^32, nowhere near int64
            // overflow. `end == -1` is text_editor's "to the end of the
            // file", the vocabulary this tool adopts; it maps to limit 0,
            // which is the read ceiling (clamp disclosed as usual).
            if (raw_offset < 1 || raw_offset > std::numeric_limits<int>::max() ||
                (end < 1 && end != -1) || end > std::numeric_limits<int>::max()) {
                return Error("view_range values must be line numbers between 1 and " +
                             std::to_string(std::numeric_limits<int>::max()) +
                             " (end may be -1 for the end of the file)");
            }
            if (end == -1) {
                raw_limit = 0;
            } else if (end < raw_offset) {
                // An inverted range is an error, not "unlimited": the old
                // mapping through raw_limit = 0 produced a full read_max_lines
                // window starting at `start` -- a huge read the model had not
                // asked for, reported as an ordinary clamped read.
                return Error("view_range end (" + std::to_string(end) +
                             ") is before start (" + std::to_string(raw_offset) + ")");
            } else {
                raw_limit = end - raw_offset + 1;
            }
        }
        return ReadWindowResult(input, path, raw_offset, raw_limit, PagingArgs::kViewRange, S());
    }

    ToolResult Create(const nlohmann::json& input, const std::filesystem::path& path) {
        if (!input.contains("file_text") || !input.at("file_text").is_string()) {
            return Error("missing required string field: file_text");
        }
        // Overwrites, matching text_editor_20250728's `create`. Diverging would
        // defeat the point of adopting that vocabulary, and it is FileWrite-gated
        // either way. Same body as `write` (WriteWholeFile): leaving this path
        // uncapped once let the model bypass write's limit through it.
        return WriteWholeFile(input, path, input.at("file_text").get<std::string>(), "file_text",
                              "Overwrote", S());
    }

    ToolResult StrReplace(const nlohmann::json& input, const std::filesystem::path& path) {
        if (!input.contains("old_str") || !input.at("old_str").is_string()) {
            return Error("missing required string field: old_str");
        }
        const auto old_str = input.at("old_str").get<std::string>();
        // Checked, not value(): a present-but-wrong-typed new_str (a number,
        // an object) threw nlohmann's type_error out of the tool instead of
        // reaching the model as a correctable field error. Absent and
        // wrong-typed say different things: "must be a string" for an absent
        // field reads as a type complaint about something the model never
        // sent.
        if (!input.contains("new_str")) {
            return Error("missing required string field: new_str (pass \"\" to delete old_str)");
        }
        if (!input.at("new_str").is_string()) {
            return Error("new_str must be a string (pass \"\" to delete old_str)");
        }
        const auto new_str = input.at("new_str").get<std::string>();
        const auto outcome =
            FileEditor::StrReplace(path, old_str, new_str, S().edit_max_editable_file_bytes);
        if (!outcome.ok) return Error(outcome.error);
        return ToolResult{false, outcome.summary + " in " + DisplayPath(input),
                          DiffDisplay(DisplayPath(input), outcome.before, outcome.after, false)};
    }

    ToolResult Insert(const nlohmann::json& input, const std::filesystem::path& path) {
        if (!input.contains("insert_line") || !input.at("insert_line").is_number_integer()) {
            return Error("missing required integer field: insert_line");
        }
        if (!input.contains("insert_text") || !input.at("insert_text").is_string()) {
            return Error("missing required string field: insert_text");
        }
        // Read as int64 and range-checked BEFORE narrowing: a value beyond int
        // range truncated/wrapped in get<int>(), and a wrapped line number
        // could pass FileEditor::Insert's own bounds check as a VALID-looking
        // line.
        const std::int64_t insert_line = input.at("insert_line").get<std::int64_t>();
        if (insert_line < 0 ||
            insert_line > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
            return Error("insert_line is out of range");
        }
        const auto outcome =
            FileEditor::Insert(path, static_cast<int>(insert_line),
                                input.at("insert_text").get<std::string>(),
                                S().edit_max_editable_file_bytes);
        if (!outcome.ok) return Error(outcome.error);
        return ToolResult{false, outcome.summary + " in " + DisplayPath(input),
                          DiffDisplay(DisplayPath(input), outcome.before, outcome.after, false)};
    }

    ToolSpec spec_;
    // The current settings: a reconfigure swaps them between calls.
    FsSettings S() const { return *live_->Get(); }
    std::shared_ptr<const common::LiveValue<FsSettings>> live_;
};

}  // namespace

std::string RenderWindow(const tools::FileWindow& window, PagingArgs paging) {
    if (window.lines.empty()) {
        return "[File has " + std::to_string(window.total_lines) +
                " line(s); the requested range is past the end.]";
    }

    std::ostringstream out;
    int line_number = window.start_line;
    for (const auto& line : window.lines) {
        out << line_number++ << '\t' << line << '\n';
    }

    // The pagination affordance has to be textual: the model sees only text, so
    // there is no structured channel to signal "there is more" through.
    if (window.truncated) {
        out << "\n[Showing lines " << window.start_line << '-' << window.end_line << " of "
            << window.total_lines << ". Pass ";
        if (paging == PagingArgs::kOffsetLimit) {
            out << "offset=" << (window.end_line + 1);
        } else {
            // A window the same size as this one, not `[N, -1]`: -1 maps to
            // the read ceiling, and following the hint would then report a
            // clip the model never asked for.
            const std::int64_t span = window.end_line - window.start_line + 1;
            const std::int64_t next_end =
                std::min<std::int64_t>(window.total_lines, window.end_line + span);
            out << "view_range=[" << (window.end_line + 1) << ", " << next_end << ']';
        }
        out << " to continue.]";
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
