#include "minimal/common/atomic_write.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>   // mkostemp
#include <cstring>
#include <string>
#include <vector>

namespace minimal::common {
namespace {

std::string Errno() { return std::strerror(errno); }

// RAII so the temp file is removed on every failure path -- otherwise a failed
// write litters the user's project directory with debris.
class ScopedTempFile {
public:
    ScopedTempFile(std::filesystem::path path, int fd) : path_(std::move(path)), fd_(fd) {}
    ~ScopedTempFile() {
        if (fd_ >= 0) ::close(fd_);
        if (!committed_ && !path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }
    ScopedTempFile(const ScopedTempFile&) = delete;
    ScopedTempFile& operator=(const ScopedTempFile&) = delete;

    int fd() const { return fd_; }
    const std::filesystem::path& path() const { return path_; }
    void set_committed() { committed_ = true; }
    void close_fd() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    std::filesystem::path path_;
    int fd_ = -1;
    bool committed_ = false;
};

// The process umask, read ONCE during static initialization -- before main,
// so before any thread exists. umask has no getter: reading it means setting
// it to 0 and back, and doing that lazily on the first write (as this once
// did) left a window where a file another thread created, or a child forked
// then, got umask 0 -- world-writable.
// Read through ProcessUmask(), never the constant: another file's static
// initializer may write before this one has run. The function-local static
// is initialized by whichever call comes first, so that write reads the real
// mask too; the constant only makes sure the read happens before main.
mode_t ProcessUmask() {
    static const mode_t kMask = [] {
        const mode_t mask = ::umask(0);
        ::umask(mask);
        return mask;
    }();
    return kMask;
}
[[maybe_unused]] const mode_t kProcessUmask = ProcessUmask();

// What mode the renamed-in inode carries.
struct ModeRule {
    // Set: always this mode, whatever an existing target had (an owner-only
    // file). Unset: an existing target's own mode, else `create_perms`.
    std::optional<std::filesystem::perms> forced;
    std::optional<std::filesystem::perms> create_perms;
};

WriteOutcome WriteAtomically(const std::filesystem::path& confined_abs_path,
                             std::string_view content, const ModeRule& rule);

}  // namespace

WriteOutcome write_file(const std::filesystem::path& confined_abs_path, std::string_view content,
                        std::optional<std::filesystem::perms> create_perms) {
    return WriteAtomically(confined_abs_path, content, ModeRule{std::nullopt, create_perms});
}

WriteOutcome write_owner_only_file(const std::filesystem::path& confined_abs_path,
                                   std::string_view content) {
    return WriteAtomically(
        confined_abs_path, content,
        ModeRule{std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                 std::nullopt});
}

namespace {

WriteOutcome WriteAtomically(const std::filesystem::path& confined_abs_path,
                             std::string_view content, const ModeRule& rule) {
    const auto& create_perms = rule.create_perms;
    WriteOutcome outcome;

    const auto parent = confined_abs_path.parent_path();
    std::error_code ec;
    if (!parent.empty() && !std::filesystem::is_directory(parent, ec)) {
        outcome.error = "parent directory does not exist: " + parent.string();
        return outcome;
    }
    // The path itself, never what a symlink at it points to: the rename
    // below replaces a link, so "created" means nothing was at the path --
    // a dangling link is replaced, not created. An owner-only write never
    // follows a link at all (a link to a directory is replaced too); a plain
    // write keeps refusing one, as it refuses the directory itself.
    const auto at_path = std::filesystem::symlink_status(confined_abs_path, ec);
    // Nothing there is the one error that answers the question (and sets
    // ec too); any other -- a loop, no search permission, a name too long
    // -- leaves the path unknown, so neither "a directory" nor "created"
    // can be judged.
    if (ec && at_path.type() != std::filesystem::file_type::not_found) {
        outcome.error = "cannot inspect " + confined_abs_path.string() + ": " + ec.message();
        return outcome;
    }
    const bool refused_directory = rule.forced.has_value()
                                       ? std::filesystem::is_directory(at_path)
                                       : std::filesystem::is_directory(confined_abs_path, ec);
    if (refused_directory) {
        outcome.error = "is a directory: " + confined_abs_path.string();
        return outcome;
    }

    outcome.created = !std::filesystem::exists(at_path);

    // Same directory as the target, so the rename below stays within one
    // filesystem and is therefore atomic.
    // A fixed-length leaf, not one derived from the target's name: a filename of
    // 249+ bytes plus the suffix would exceed NAME_MAX and fail a write whose
    // target itself is valid.
    std::string temp_template = (parent / ".minimal-write.XXXXXX").string();
    std::vector<char> temp_path(temp_template.begin(), temp_template.end());
    temp_path.push_back('\0');

    // Close-on-exec from creation (mkostemp), not set after it: the fd
    // carries the file's new content, and a bash command forked from a
    // concurrent session's worker in between would inherit it. Part of the
    // fd-hygiene discipline; the bash pipes set theirs too.
    const int fd = ::mkostemp(temp_path.data(), O_CLOEXEC);
    if (fd < 0) {
        outcome.error = "cannot create temp file next to target: " + Errno();
        return outcome;
    }
    ScopedTempFile temp(std::filesystem::path(temp_path.data()), fd);

    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            outcome.error = "write failed: " + Errno();
            return outcome;
        }
        if (n == 0) {  // no progress and no error: retrying would spin
            outcome.error = "write failed: no bytes written";
            return outcome;
        }
        written += static_cast<std::size_t>(n);
    }

    // Mode for the inode the rename installs. The rename swaps the temp inode
    // in wholesale, so an existing file's permissions live or die with what the
    // temp file carries: the previous unconditional 0644 stripped executable
    // bits and widened 0600 private files on their next edit. An existing
    // target keeps its own mode; a new file gets the usual 0644.
    // A symlink at the path is no existing target: the rename installs a NEW
    // inode there, and the link's target is another file. Its mode, copied
    // over, gave an owner-only write the 0644 of whatever the link pointed
    // at and a plain write the target's 0777, a mode no new file gets; a
    // target that could not be stat'ed failed the write.
    const bool replaces_link = std::filesystem::is_symlink(at_path);
    if (rule.forced.has_value()) {
        // Never the target's mode, so never a stat of it either: the target
        // may be a symlink, and nothing here follows it -- the rename below
        // replaces the link itself.
        if (::fchmod(fd, static_cast<mode_t>(*rule.forced & std::filesystem::perms::mask)) != 0) {
            outcome.error = "cannot set the file's mode: " + Errno();
            return outcome;
        }
    } else if (struct stat st {};
               !outcome.created && !replaces_link && ::stat(confined_abs_path.c_str(), &st) == 0) {
        if (::fchmod(fd, st.st_mode & static_cast<mode_t>(std::filesystem::perms::mask)) != 0) {
            outcome.error = "cannot preserve file mode: " + Errno();
            return outcome;
        }
    } else if (!outcome.created && !replaces_link && errno != ENOENT) {
        // ENOENT: the file went since it was seen, so nothing's mode to
        // keep -- a fresh file's (below). Anything else is a target we
        // cannot read.
        outcome.error = "cannot stat target to preserve its mode: " + Errno();
        return outcome;
    } else if (create_perms.has_value()) {
        // Caller-specified mode for a fresh file (a credentials store: never
        // group/other-readable). mkstemp's own 0600 is already correct for
        // that case, but set it explicitly rather than relying on an
        // implementation detail of mkstemp to keep meaning what it means here.
        // fchmod on the open fd, never chmod by path, in every branch: in a
        // directory others can write to, the temp could be swapped for a
        // symlink between mkstemp and a by-path chmod, which would follow it.
        if (::fchmod(fd, static_cast<mode_t>(*create_perms & std::filesystem::perms::mask)) != 0) {
            outcome.error = "cannot set requested file mode: " + Errno();
            return outcome;
        }
    } else {
        // mkstemp creates 0600; give the file what a normal create would:
        // read-write for all, filtered by the process umask (a user with
        // umask 077 must not get world-readable files from the write tool).
        constexpr auto kCreateMode = std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write |
                                     std::filesystem::perms::group_read |
                                     std::filesystem::perms::group_write |
                                     std::filesystem::perms::others_read |
                                     std::filesystem::perms::others_write;
        auto mode = kCreateMode & ~static_cast<std::filesystem::perms>(ProcessUmask()) &
                    std::filesystem::perms::all;
        // Over a link to a private file (a dotfile repo's 0600 config), no
        // wider than that file: the replacement holds what it held.
        if (struct stat st {}; replaces_link) {
            if (::stat(confined_abs_path.c_str(), &st) == 0) {
                mode &= static_cast<std::filesystem::perms>(st.st_mode) &
                        std::filesystem::perms::all;
            } else if (errno != ENOENT) {
                // A dangling link's target is a new file; an unreadable one
                // (ELOOP, EACCES) might be private, and guessing wider is
                // the one wrong answer.
                outcome.error = "cannot read the link target's mode: " + Errno();
                return outcome;
            }
        }
        if (::fchmod(fd, static_cast<mode_t>(mode)) != 0) {
            // Fail the write rather than rename silently-wrong modes in: a
            // chmod failure here would otherwise publish 0600 where 0644 was
            // intended (or vice versa after a umask change).
            outcome.error = "cannot set default file mode: " + Errno();
            return outcome;
        }
    }

    // Durability before visibility: fsync the contents (with the mode already
    // set, so both persist together), then rename. Renaming a file whose data
    // is still only in the page cache would make it visible before it is
    // persistent.
    int synced = 0;
    do {
        synced = ::fsync(fd);
    } while (synced != 0 && errno == EINTR);
    if (synced != 0) {
        outcome.error = "fsync failed: " + Errno();
        return outcome;
    }
    temp.close_fd();

    std::filesystem::rename(temp.path(), confined_abs_path, ec);
    if (ec) {
        outcome.error = "rename failed: " + ec.message();
        return outcome;
    }
    temp.set_committed();

    // The rename is only durable once the DIRECTORY entry naming the new file
    // is. Best-effort: some filesystems do not support directory fsync, and the
    // write itself is already safe at that point.
    const int dir_fd =
        ::open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        (void)::close(dir_fd);
    }

    outcome.ok = true;
    outcome.bytes_written = written;
    return outcome;
}

}  // namespace

}  // namespace minimal::common
