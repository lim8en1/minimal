#include "minimal/config/project_trust.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/project_dirs.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/config/policy.hpp"

namespace minimal::config {

// The recorded answers, or nullopt (with `error`) when the file exists but
// cannot be READ. A missing file is "nothing decided"; an absent "declined"
// is an empty one. A file that reads but does not parse is set to
// `malformed` and also reads as nothing decided: its answers are lost either
// way, and a new answer is how it recovers.
std::optional<ProjectTrust::Recorded> ProjectTrust::TryRead(const std::filesystem::path& state_file,
                                                            std::string& error, bool& malformed) {
    malformed = false;
    Recorded recorded;
    std::error_code ec;
    if (!std::filesystem::exists(state_file, ec)) {
        if (!ec) return recorded;
        error = ec.message();
        return std::nullopt;
    }
    const auto file = common::ReadFile(state_file, common::kMaxConfigFileBytes);
    if (!file.ok()) {
        error = file.error;
        return std::nullopt;
    }
    try {
        const auto doc = nlohmann::json::parse(file.contents);
        // Lists of strings, or malformed: a range-for over a bare string
        // yields the string itself, so {"trusted": "/repo"} would grant trust
        // instead of failing closed.
        const auto list = [&doc](const char* key) -> const nlohmann::json& {
            const auto& value = doc.at(key);
            if (!value.is_array()) {
                throw std::runtime_error(std::string("\"") + key + "\" is not a list");
            }
            return value;
        };
        for (const auto& entry : list("trusted")) recorded.trusted.insert(entry.get<std::string>());
        if (doc.contains("declined")) {
            for (const auto& entry : list("declined")) {
                recorded.declined.insert(entry.get<std::string>());
            }
        }
    } catch (const std::exception& e) {
        error = e.what();
        malformed = true;
        return Recorded{};
    }
    return recorded;
}

// At load an unreadable or malformed file is "nothing decided" -- the
// fail-closed direction (nothing trusted; the startup question is asked
// again) -- and the problem is logged.
ProjectTrust::Recorded ProjectTrust::Read(const std::filesystem::path& state_file) {
    std::string error;
    bool malformed = false;
    auto recorded = TryRead(state_file, error, malformed);
    if (!error.empty()) {
        common::DefaultLogger().warn("{}: ignoring unreadable trusted-directories file: {}",
                                     state_file.string(), error);
    }
    return recorded ? std::move(*recorded) : Recorded{};
}

ProjectTrust::Stamp ProjectTrust::StampOf(const std::filesystem::path& state_file) {
    struct stat st {};
    if (::stat(state_file.c_str(), &st) != 0) return {};
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(state_file, ec);
    return {true, static_cast<std::uintmax_t>(st.st_ino), static_cast<std::uintmax_t>(st.st_size),
            ec ? std::filesystem::file_time_type{} : mtime};
}

ProjectTrust::ProjectTrust(std::filesystem::path state_file, ProjectLocalMode mode)
    : state_file_(std::move(state_file)), mode_(mode) {
    // As every later query reads it: a file unreadable now is retried.
    std::lock_guard<std::mutex> lock(mutex_);
    recorded_stamp_ = Unread();
    RefreshLocked();
}

void ProjectTrust::RefreshLocked() const {
    // A stamp per query (stat and mtime): the answers themselves are re-read
    // only when the file changed, which is when an answer was recorded.
    const Stamp now = StampOf(state_file_);
    if (now == recorded_stamp_) return;
    std::string error;
    bool malformed = false;
    auto recorded = TryRead(state_file_, error, malformed);
    // Malformed or unreadable: nothing allowed (as at startup). Only a read
    // that failed (an I/O error, not the content) leaves the stamp untaken,
    // so the next query tries again; each version is warned about once.
    recorded_ = recorded ? std::move(*recorded) : Recorded{};
    if (recorded) recorded_stamp_ = now;
    if (!error.empty() && unreadable_stamp_ != now) {
        unreadable_stamp_ = now;
        common::DefaultLogger().warn("{}: ignoring unreadable trusted-directories file: {}",
                                     state_file_.string(), error);
    }
}

std::filesystem::path ProjectTrust::RootFor(const std::filesystem::path& project_root) {
    const ProjectDirs dirs(project_root);
    return dirs.dirs().empty() ? std::filesystem::path{} : dirs.dirs().back();
}

// Allows runs on every project-content lookup (each command listing, skill
// and context read), and RootFor stats .git up the whole ancestry: the answer
// is remembered -- keyed by the CANONICAL project path, resolved on every
// call. Keyed by the caller's string, a retargeted symlink (or a directory
// swapped for one) kept answering with the old location's root while
// content was read from the new one; canonical, a changed target is a
// different key. What is still remembered is only the .git markers above a
// given canonical path: a root that gains or loses its .git mid-run keeps
// its first answer until the server restarts.
std::filesystem::path ProjectTrust::MemoRootFor(const std::filesystem::path& project_root) const {
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(project_root, ec);
    if (ec) return RootFor(project_root);  // nothing stable to key by: never remembered
    const std::string key = canonical.string();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = root_memo_.find(key); it != root_memo_.end()) return it->second;
    }
    std::filesystem::path root = RootFor(canonical);  // filesystem walk, unlocked
    std::lock_guard<std::mutex> lock(mutex_);
    if (root_memo_.size() >= kTrustRootMemoEntries) root_memo_.clear();
    root_memo_.emplace(key, root);
    return root;
}

namespace {

// The cross-process half of Update's read-modify-write: an flock on the
// state file's DIRECTORY, so no lock file is left behind, waited for up to
// kTrustFileLockWait -- two servers answering at once both get recorded.
// flock belongs to the open file description, so Update's own mutex covers
// this process and this covers the others. A filesystem that cannot lock a
// directory at all (some network and FUSE mounts) leaves only the in-process
// half: two servers answering in the same instant could then lose one
// answer, which is better than no answer ever being recorded there.
class TrustFileLock {
public:
    explicit TrustFileLock(const std::filesystem::path& dir)
        : fd_(::open(dir.c_str(), O_RDONLY | O_CLOEXEC)) {
        if (fd_ < 0) {
            throw std::runtime_error("cannot open " + dir.string() + ": " + std::strerror(errno));
        }
        const auto deadline = std::chrono::steady_clock::now() + kTrustFileLockWait;
        while (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            const int error = errno;
            if (error == ENOTSUP || error == EOPNOTSUPP || error == ENOLCK) {
                common::DefaultLogger().warn(
                    "{}: the filesystem cannot lock it ({}); recording the trust answer "
                    "without the cross-process lock",
                    dir.string(), std::strerror(error));
                return;
            }
            if (error != EWOULDBLOCK && error != EINTR) {
                ::close(fd_);
                throw std::runtime_error(std::strerror(error));
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                ::close(fd_);
                throw std::runtime_error("another minimal-server is recording a trust answer");
            }
            std::this_thread::sleep_for(kTrustFileLockPoll);
        }
    }
    ~TrustFileLock() { ::close(fd_); }  // closing releases the flock
    TrustFileLock(const TrustFileLock&) = delete;
    TrustFileLock& operator=(const TrustFileLock&) = delete;

private:
    int fd_;
};

std::size_t CountFiles(const std::filesystem::path& dir, std::string_view extension) {
    std::error_code ec;
    std::size_t count = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code type_ec;
        // Dot-named files too: the preset listing loads them, and this count
        // is what a trust grant discloses.
        if (it->is_regular_file(type_ec) && it->path().extension() == extension) {
            ++count;
        }
    }
    return count;
}

std::string Plural(std::size_t n, const char* singular, const char* plural) {
    return std::to_string(n) + " " + (n == 1 ? singular : plural);
}

}  // namespace

ProjectLocalInventory InspectProjectLocal(const std::filesystem::path& project_root,
                                          const ProjectContentProvider* plugins) {
    std::vector<ProjectContentCount> found{{"agent", "agents", 0}};
    const ProjectDirs dirs(project_root);
    for (const auto& dir : dirs.dirs()) {
        found[0].count += CountFiles(common::ProjectLocalDir(dir) / "agents", ".md");
    }
    if (plugins != nullptr) plugins->DescribeProjectContent(project_root, found);

    ProjectLocalInventory out;
    for (const auto& item : found) {
        if (item.count == 0) continue;
        const auto same = std::find_if(out.items.begin(), out.items.end(),
                                       [&](const auto& e) { return e.singular == item.singular; });
        if (same != out.items.end()) {
            same->count += item.count;
        } else {
            out.items.push_back(item);
        }
    }
    return out;
}

std::size_t ProjectLocalInventory::CountOf(std::string_view singular) const {
    for (const auto& item : items) {
        if (item.singular == singular) return item.count;
    }
    return 0;
}

std::string ProjectLocalInventory::Describe() const {
    std::vector<std::string> parts;
    for (const auto& item : items) {
        parts.push_back(Plural(item.count, item.singular.c_str(), item.plural.c_str()));
    }
    if (parts.empty()) return "nothing";
    std::string joined = parts.front();
    for (std::size_t i = 1; i < parts.size(); ++i) joined += ", " + parts[i];
    return joined;
}

bool ProjectTrust::IsTrusted(const std::filesystem::path& project_root) const {
    const std::filesystem::path root = MemoRootFor(project_root);
    if (root.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshLocked();
    return recorded_.trusted.count(root.string()) != 0;
}

TrustDecision ProjectTrust::Decision(const std::filesystem::path& project_root) const {
    const std::filesystem::path root = MemoRootFor(project_root);
    if (root.empty()) return TrustDecision::kUndecided;
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshLocked();
    if (recorded_.trusted.count(root.string()) != 0) return TrustDecision::kTrusted;
    if (recorded_.declined.count(root.string()) != 0) return TrustDecision::kDeclined;
    return TrustDecision::kUndecided;
}

bool ProjectTrust::Allows(const std::filesystem::path& project_root) const {
    if (project_root.empty()) return false;
    switch (mode_) {
        case ProjectLocalMode::kAll: return true;
        case ProjectLocalMode::kNone: return false;
        case ProjectLocalMode::kTrusted: return IsTrusted(project_root);
    }
    return false;
}

bool ProjectTrust::Update(const std::filesystem::path& project_root, bool trust,
                          std::string& error) {
    const std::filesystem::path root = MemoRootFor(project_root);
    if (root.empty()) {
        if (!trust) return true;
        error = "no project directory to trust";
        return false;
    }
    // Updates serialize on their own mutex, not mutex_: the cross-process
    // lock below may be waited for (kTrustFileLockWait), and every trust
    // query -- listings, skills, context reads -- takes mutex_.
    std::lock_guard<std::mutex> update_lock(update_mutex_);
    // Read-modify-write under the cross-process lock, starting from the FILE:
    // another server sharing this config dir may have recorded grants since
    // this one loaded, and writing the in-memory set would drop them.
    std::optional<TrustFileLock> file_lock;
    try {
        std::filesystem::create_directories(state_file_.parent_path());
        file_lock.emplace(state_file_.parent_path());
    } catch (const std::exception& e) {
        error = "could not lock " + state_file_.string() + ": " + e.what();
        return false;
    }
    // A file that is there but cannot be read (permissions, over the size
    // cap, an I/O error) is not overwritten: what it holds -- every other
    // project's answer -- would be replaced by this one alone. (A malformed
    // one is: nothing in it is readable either way.)
    std::string read_error;
    bool malformed = false;
    const auto read = TryRead(state_file_, read_error, malformed);
    if (!read) {
        error = "could not read " + state_file_.string() + ": " + read_error;
        return false;
    }
    const Recorded& recorded = *read;
    Recorded next = recorded;
    (trust ? next.trusted : next.declined).insert(root.string());
    (trust ? next.declined : next.trusted).erase(root.string());
    if (next != recorded) {
        nlohmann::json doc{{"version", 1},
                           {"trusted", nlohmann::json::array()},
                           {"declined", nlohmann::json::array()}};
        for (const auto& entry : next.trusted) doc["trusted"].push_back(entry);
        for (const auto& entry : next.declined) doc["declined"].push_back(entry);
        const auto outcome = common::write_file(
            state_file_, doc.dump(2) + "\n",
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        if (!outcome.ok) {
            error = outcome.error;
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    recorded_ = std::move(next);
    recorded_stamp_ = StampOf(state_file_);
    return true;
}

bool ProjectTrust::Trust(const std::filesystem::path& project_root, std::string& error) {
    return Update(project_root, /*trust=*/true, error);
}

bool ProjectTrust::Decline(const std::filesystem::path& project_root, std::string& error) {
    return Update(project_root, /*trust=*/false, error);
}

std::vector<std::filesystem::path> ProjectTrust::trusted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshLocked();
    return {recorded_.trusted.begin(), recorded_.trusted.end()};
}

}  // namespace minimal::config
