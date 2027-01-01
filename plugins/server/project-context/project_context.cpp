#include "project_context.hpp"

#include "minimal/common/utf8.hpp"
#include "minimal/common/config_reader.hpp"
#include "minimal/common/plugin_config_label.hpp"

#include "minimal/common/logger.hpp"
#include "minimal/common/policy.hpp"

#include <cstdint>
#include <fstream>
#include <new>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace minimal::project_context {
namespace {

// Reads at most limit bytes (limit 0 or less: the whole file) and reports
// whether anything was cut. Reading past the bound is what makes "truncated"
// a fact rather than a second stat call racing the read.
bool ReadBoundedOrThrow(const std::filesystem::path& path, std::int64_t limit, std::string& out,
                        bool& truncated, std::uintmax_t& total_bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    // In chunks, never a limit-sized buffer up front: a large max_bytes is
    // the file's size at most, not an allocation (that threw, and the
    // contributor went silently off).
    std::string buffer;
    std::string chunk(common::kReadChunkBytes, '\0');
    while (limit <= 0 || static_cast<std::int64_t>(buffer.size()) <= limit) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        if (in.bad()) return false;
        buffer.append(chunk.data(), static_cast<std::size_t>(in.gcount()));
        if (in.eof()) break;
    }

    if (limit > 0 && static_cast<std::int64_t>(buffer.size()) > limit) {
        // At a character boundary: a split UTF-8 sequence would reach every
        // provider's request.
        buffer = common::TruncateUtf8Bytes(buffer, static_cast<std::size_t>(limit));
        truncated = true;
    }
    std::error_code ec;
    total_bytes = std::filesystem::file_size(path, ec);
    // Unknown (0) rather than the cut buffer's own size: "the first N of N
    // bytes" would contradict the truncation it reports.
    if (ec) total_bytes = truncated ? 0 : buffer.size();
    out = std::move(buffer);
    return true;
}

// The loader never throws (project_context.hpp): a file too large to hold
// in memory is a read that failed, like any other -- but said as what it is,
// in `why`, not as the permissions problem an unopenable file is.
bool ReadBounded(const std::filesystem::path& path, std::int64_t limit, std::string& out,
                 bool& truncated, std::uintmax_t& total_bytes, std::string& why) {
    try {
        if (ReadBoundedOrThrow(path, limit, out, truncated, total_bytes)) return true;
        why = "could not be read (check permissions)";
    } catch (const std::bad_alloc&) {
        why = "is too large to hold in memory (set a smaller max_bytes)";
    } catch (const std::length_error&) {
        why = "is too large to hold in memory (set a smaller max_bytes)";
    } catch (const std::exception& error) {
        why = std::string("could not be read: ") + error.what();
    }
    out.clear();
    truncated = false;
    total_bytes = 0;
    return false;
}

}  // namespace

std::optional<ProjectContext> LoadProjectContext(const std::filesystem::path& project_root,
                                                 const ProjectContextSettings& settings,
                                                 std::string* error) {
    if (error) error->clear();
    // No root is no project: weakly_canonical("") may be the server's cwd.
    if (settings.files.empty() || project_root.empty()) return std::nullopt;

    // Walk from the real root: a symlinked project_root must not make the
    // ancestor search start somewhere its project_root does not actually sit.
    // Same canonicalize-first stance as path_confinement. Failure keeps the
    // path as given -- a root that cannot be resolved is still worth one
    // direct lookup.
    std::error_code ec;
    std::filesystem::path origin = std::filesystem::weakly_canonical(project_root, ec);
    if (ec) origin = project_root;

    // Nearest directory first, then the configured file order within it: a
    // CLAUDE.md in the project outranks an AGENTS.md three levels up, because
    // closer instructions are more specific. Without search_ancestors the
    // walk is one directory deep -- the documented default.
    for (std::filesystem::path dir = origin;
         !dir.empty();
         dir = settings.search_ancestors ? dir.parent_path() : std::filesystem::path()) {
        for (const std::string& name : settings.files) {
            const std::filesystem::path candidate = dir / name;
            ec.clear();
            if (!std::filesystem::is_regular_file(candidate, ec) || ec) continue;
            // is_regular_file follows symlinks, and the body goes straight into
            // the system prompt (and to the provider) with no permission
            // prompt: a cloned repo's AGENTS.md -> ~/.aws/credentials must not
            // be read. The resolved file has to stay inside the directory it
            // was found in.
            {
                const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
                if (ec) continue;
                const auto rel = resolved.lexically_relative(dir);
                if (rel.empty() || *rel.begin() == "..") continue;
            }

            ProjectContext context;
            context.source_path = candidate;
            context.file_name = name;
            context.relative_path = candidate.lexically_relative(origin).generic_string();
            std::string why;
            if (!ReadBounded(candidate, settings.max_bytes, context.body, context.truncated,
                             context.total_bytes, why)) {
                if (error != nullptr) {
                    *error = "project context file " + candidate.string() + " " + why;
                }
                return std::nullopt;
            }
            // An empty (or whitespace-only) file carries no instructions; skip
            // it and keep looking rather than rendering a section of nothing.
            // A cut one is not empty: its kept head may be blank, but the
            // marker says there is more.
            if (!context.truncated &&
                context.body.find_first_not_of(" \t\r\n") == std::string::npos) {
                continue;
            }
            return context;
        }
        if (!settings.search_ancestors) break;
        // parent_path() is a fixed point at the filesystem root ("/" -> "/"),
        // so the path never empties; stop the walk when the parent stops
        // shrinking. Same idiom as project_dirs.cpp.
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

agent::ContextSection ProjectContextSection(const ProjectContext& context) {
    // A cut file whose kept head is empty (a cap inside its first
    // character) still says it was cut.
    if (context.body.empty() && !context.truncated) return {};
    agent::ContextSection section{"Project instructions", {}, {}};
    // The path relative to the project root, so a file found higher up
    // (search_ancestors) reads `../AGENTS.md`, never as if it sat in the root.
    section.source = context.relative_path.empty() ? context.file_name : context.relative_path;
    section.body = context.body;
    if (context.truncated) {
        // The marker alone when nothing was kept: no blank lines ahead of it.
        if (!section.body.empty()) section.body += "\n\n";
        section.body += "[... " + context.file_name + " truncated: showing the first " +
                        std::to_string(context.body.size()) +
                        (context.total_bytes > context.body.size()
                             ? " of " + std::to_string(context.total_bytes)
                             : std::string()) +
                        " bytes]";
    }
    return section;
}

ProjectContextSettings ParseProjectContextSettings(const nlohmann::json& config) {
    ProjectContextSettings result;
    config::Reader reader(config, common::PluginConfigLabel(common::kPluginConfigDirName, "project-context"));
    reader.Describe("search_ancestors",
                    {"Also walk up from the project root, nearest directory first."});
    reader.Describe("max_bytes", {"Longer files are cut with a marker; 0 = unlimited."});
    reader.Describe("files", {"Plain file names tried in order within each directory."});
    reader.Default("files", result.files);
    result.search_ancestors = reader.Bool("search_ancestors", result.search_ancestors);
    result.max_bytes = reader.Int("max_bytes", result.max_bytes, 0);
    if (auto files = reader.MaybeStringList("files")) {
        for (const auto& name : *files) {
            // File NAMES, not paths: the loader composes them against
            // project_root (and, with search_ancestors, its ancestors). A
            // separator would silently redefine the search, and an absolute
            // path would not follow the session at all.
            if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
                name == "." || name == "..") {
                reader.Fail("files", "entries must be plain file names, not paths ('" + name + "')");
            }
        }
        result.files = std::move(*files);
    }
    reader.Finish();
    return result;
}

namespace {

class ProjectContextContributor final : public minimal::agent::ContextContributor {
public:
    ProjectContextContributor(ProjectContextSettings settings,
                              const config::ProjectTrustQuery* trust)
        : settings_(std::move(settings)), trust_(trust) {}

    std::optional<minimal::agent::ContextSection> Contribute(
        const minimal::agent::ContextRequest& request) override {
        // Untrusted: silent here. Core's trust notice names the file
        // (describe_project_content), once per session, with the fix.
        if (trust_ != nullptr && !trust_->Allows(request.project_root)) return std::nullopt;
        // Absence is the normal state and silent; a file that exists but
        // cannot be read is worth one warning -- the operator wrote
        // instructions and got silence.
        std::string error;
        auto context =
            LoadProjectContext(request.project_root, settings_, &error);
        if (!context) {
            if (!error.empty()) {
                minimal::common::DefaultLogger().warn("session {}: {}", request.session_id, error);
            }
            return std::nullopt;
        }
        minimal::common::DefaultLogger().info("session {}: loaded project context from {}",
                                              request.session_id, context->source_path.string());
        // Its own truncation marker, sized by max_bytes below; core frames it.
        return ProjectContextSection(*context);
    }

    // Operator-authored framing of the project: ahead of everything else.
    int priority() const override { return 0; }
    // Sized by its own max_bytes (applied while loading, with a marker), not
    // the generic per-section cap.
    std::optional<std::int64_t> max_bytes() const override { return 0; }

private:
    ProjectContextSettings settings_;
    const config::ProjectTrustQuery* trust_;
};

}  // namespace

std::shared_ptr<agent::ContextContributor> MakeProjectContextContributor(
    ProjectContextSettings settings, const config::ProjectTrustQuery* trust) {
    return std::make_shared<ProjectContextContributor>(std::move(settings), trust);
}

}  // namespace minimal::project_context
