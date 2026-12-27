#include "minimal/agent/session_groups.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <system_error>

#include "minimal/common/clock.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/session/policy.hpp"

namespace minimal::agent {
namespace {

constexpr std::string_view kNewPrefix = "new:";

// A ULID as GenerateUlid writes it: Crockford base32, upper case. Group
// names are lower case, so the two forms never collide.
bool LooksLikeUlid(std::string_view text) {
    constexpr std::size_t kUlidChars = 26;  // NOLINT(readability-magic-numbers): ULID spec length
    if (text.size() != kUlidChars) return false;
    for (const char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) return false;
    }
    return true;
}

// "<name>@<path>" -> (name, canonical path); no '@' -> (ref, current).
std::pair<std::string, std::string> SplitQualified(std::string_view ref,
                                                   const std::string& current_project) {
    const auto at = ref.find('@');
    if (at == std::string_view::npos) {
        return {std::string(ref), CanonicalProjectPath(current_project)};
    }
    return {std::string(ref.substr(0, at)), CanonicalProjectPath(ref.substr(at + 1))};
}

// A generated name's stem: the tool or preset, lower-cased, with anything
// outside the slug alphabet turned into '-'. Generated, not user-typed, so
// rewriting is fine here.
std::string Slugify(std::string_view text) {
    std::string out;
    for (const char raw : text) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(raw)));
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '_' || c == '-';
        out += ok ? c : '-';
    }
    while (!out.empty() && (out.front() == '-' || out.front() == '.' || out.front() == '_')) {
        out.erase(out.begin());
    }
    return out.empty() ? std::string("group") : out;
}

std::string Today() {
    const std::time_t now = common::UnixMillisToTimeT(common::NowMillis());
    std::tm local{};
    localtime_r(&now, &local);
    char buffer[sizeof("YYYY-MM-DD")];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local);
    return buffer;
}

std::string InvalidNameError(std::string_view name) {
    return "'" + std::string(name) +
           "' is not a group name: use lowercase letters, digits, '.', '_' and '-', starting "
           "with a letter or digit, at most " +
           std::to_string(session::kGroupNameMaxChars) + " characters";
}

}  // namespace

// The slug alphabet only. A STORED name may run past kGroupNameMaxChars by
// its collision suffix, so lookups check the shape, not the length.
static bool IsGroupSlug(std::string_view name) {
    if (name.empty()) return false;
    const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!alnum(name.front())) return false;
    for (const char c : name) {
        if (!alnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

bool IsValidGroupName(std::string_view name) {
    return IsGroupSlug(name) && name.size() <= static_cast<std::size_t>(session::kGroupNameMaxChars);
}

std::optional<std::string> NormalizeGroupTitle(std::string_view title, std::string& error) {
    std::size_t begin = 0;
    std::size_t end = title.size();
    while (begin < end && common::IsAsciiSpace(title[begin])) ++begin;
    while (end > begin && common::IsAsciiSpace(title[end - 1])) --end;
    const std::string trimmed(title.substr(begin, end - begin));
    if (std::any_of(trimmed.begin(), trimmed.end(),
                    [](char c) { return std::iscntrl(static_cast<unsigned char>(c)) != 0; })) {
        error = "a group title is one line of text: no control characters";
        return std::nullopt;
    }
    if (common::CountCodePoints(trimmed) > static_cast<std::size_t>(session::kGroupTitleMaxChars)) {
        error = "a group title is at most " + std::to_string(session::kGroupTitleMaxChars) +
                " characters";
        return std::nullopt;
    }
    return trimmed;
}

std::string QualifiedGroupName(const session::GroupRecord& group,
                               const std::string& current_project) {
    if (group.project_root == current_project) return group.name;
    return group.name + "@" + group.project_root;
}

std::string CanonicalProjectPath(std::string_view path) {
    std::filesystem::path raw(path);
    if (!raw.is_absolute()) return {};
    // Lexical only: a session's project_root is stored as its client sent it
    // (the client's resolved cwd), and a group's home must compare equal to
    // it. Symlinks are resolved by the client (as for --workdir) and, for a
    // lookup, by ResolveGroupRef's second try.
    std::string normal = raw.lexically_normal().string();
    while (normal.size() > 1 && normal.back() == '/') normal.pop_back();
    return normal;
}

bool IsNewGroupSpec(std::string_view ref) { return ref.rfind(kNewPrefix, 0) == 0; }

std::optional<session::GroupRecord> ResolveGroupRef(const session::SessionDatabase& db,
                                                    std::string_view ref,
                                                    const std::string& current_project,
                                                    std::string& error) {
    if (IsNewGroupSpec(ref)) {
        error = "'" + std::string(ref) + "' creates a group; name an existing one here";
        return std::nullopt;
    }
    if (LooksLikeUlid(ref)) {
        auto group = db.GetGroup(std::string(ref));
        if (group) return group;
        // Upper-case letters never appear in a name, but an all-digit
        // 26-character name looks like an id: try it as a name too.
        if (ref.find_first_not_of("0123456789") != std::string_view::npos) {
            error = "no group with id " + std::string(ref);
            return std::nullopt;
        }
    }
    const auto [name, project] = SplitQualified(ref, current_project);
    if (!IsGroupSlug(name)) {
        error = InvalidNameError(name);
        return std::nullopt;
    }
    if (project.empty()) {
        error = ref.find('@') != std::string_view::npos
                    ? "group '" + std::string(ref) + "': the path after '@' must be absolute"
                    : "group '" + std::string(ref) + "': no project to look it up in; name one "
                      "as " + std::string(ref) + "@<dir>";
        return std::nullopt;
    }
    auto group = db.FindGroup(project, name);
    if (!group) {
        // The same directory reached through a symlink.
        std::error_code ec;
        const auto resolved = std::filesystem::weakly_canonical(project, ec).string();
        if (!ec && resolved != project) group = db.FindGroup(resolved, name);
    }
    if (!group) error = "no group '" + name + "' in " + project;
    return group;
}

std::optional<session::GroupRecord> CreateGroupFromSpec(session::SessionDatabase& db,
                                                        std::string_view ref,
                                                        const std::string& current_project,
                                                        const std::string& fallback_name,
                                                        session::NewGroup base,
                                                        std::string& error, bool* created) {
    if (!IsNewGroupSpec(ref)) {
        error = "'" + std::string(ref) + "' does not create a group (new:<name>)";
        return std::nullopt;
    }
    auto [name, project] = SplitQualified(ref.substr(kNewPrefix.size()), current_project);
    if (project.empty()) {
        error = "group '" + std::string(ref) + "': the path after '@' must be absolute";
        return std::nullopt;
    }
    if (name.empty()) {
        const std::string stem = Slugify(fallback_name);
        const std::string date = "-" + Today();
        name = stem.substr(0, session::kGroupNameMaxChars - date.size()) + date;
    }
    if (!IsValidGroupName(name)) {
        error = InvalidNameError(name);
        return std::nullopt;
    }
    base.name = name;
    base.project_root = project;
    return db.CreateGroup(base, created);
}

}  // namespace minimal::agent
