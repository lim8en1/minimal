#include "minimal/tools/path_confinement.hpp"

#include <system_error>

#include "minimal/tools/policy.hpp"

namespace minimal::tools {

namespace {

// weakly_canonical, with a dangling symlink followed to where it points.
// weakly_canonical stops at the first component that does not exist, and a
// link whose target is missing does not exist to status(), so the link's own
// path was returned: `echo x > link` judged inside the project while the
// shell creates the target outside it. Each such link is replaced by its
// target and the rest re-resolved, as the kernel would on a create.
std::filesystem::path ResolveForCreate(std::filesystem::path candidate, std::error_code& ec) {
    for (int hop = 0; hop <= kMaxDanglingSymlinkHops; ++hop) {
        std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
        if (ec) return {};
        std::filesystem::path prefix;
        auto part = resolved.begin();
        for (; part != resolved.end(); ++part) {
            const std::filesystem::path next = prefix / *part;
            std::error_code status_ec;
            const auto status = std::filesystem::symlink_status(next, status_ec);
            // An error that is not "no such entry" (EACCES, EIO): unknown,
            // so refused -- not read as a create.
            if (status.type() == std::filesystem::file_type::none) {
                ec = status_ec ? status_ec : std::make_error_code(std::errc::io_error);
                return {};
            }
            if (!std::filesystem::exists(status)) return resolved;   // the rest is created
            if (std::filesystem::is_symlink(status)) break;           // dangling: follow it
            prefix = next;
        }
        if (part == resolved.end()) return resolved;
        std::filesystem::path target = std::filesystem::read_symlink(prefix / *part, ec);
        if (ec) return {};
        std::filesystem::path rest;
        for (++part; part != resolved.end(); ++part) rest /= *part;
        candidate = target.is_absolute() ? target : prefix / target;
        if (!rest.empty()) candidate /= rest;   // `/ ""` would add a trailing separator
    }
    ec = std::make_error_code(std::errc::too_many_symbolic_link_levels);
    return {};
}

}  // namespace

ConfineResult confine(const std::filesystem::path& project_root,
                       const std::string& user_supplied,
                       bool must_exist) {
    ConfineResult result;

    if (user_supplied.find('\0') != std::string::npos) {
        result.error = "path contains an embedded NUL";
        return result;
    }

    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(project_root, ec);
    if (ec) {
        result.error = "cannot resolve project_root: " + ec.message();
        return result;
    }

    const std::filesystem::path candidate = project_root / user_supplied;
    std::filesystem::path resolved;
    if (must_exist) {
        resolved = std::filesystem::canonical(candidate, ec);
    } else {
        resolved = ResolveForCreate(candidate, ec);
    }
    if (ec) {
        // Covers symlink loops (ELOOP) and any other path the filesystem itself
        // cannot canonicalize.
        result.error = "cannot resolve path: " + ec.message();
        return result;
    }

    result.absolute_path = resolved;
    result.ok = true;

    const std::filesystem::path relative = resolved.lexically_relative(canonical_root);
    result.outside_project_root = relative.empty() || relative.begin()->string() == "..";
    result.relative_to_root = relative;
    return result;
}

std::string ProjectRelativePrefix(const ConfineResult& resolved, bool is_dir) {
    if (!resolved.ok) return "";
    const auto& rel = resolved.relative_to_root;
    if (rel.empty() || rel.is_absolute()) return "";
    if (rel == ".") return "";  // the root itself: bare names are already correct
    // An outside-root result lexically relatives to a ".."-prefixed path;
    // prefixing with it would point every emitted path out of the project.
    if (rel.begin()->string() == "..") return "";
    if (is_dir) return rel.generic_string() + "/";
    // A file: the walker reports it under its bare filename, so the prefix is
    // the PARENT's project-relative directory ("sub/" for sub/solo.txt), not
    // the file's own path.
    const auto parent = rel.parent_path();
    if (parent.empty() || parent == ".") return "";
    return parent.generic_string() + "/";
}

}  // namespace minimal::tools
