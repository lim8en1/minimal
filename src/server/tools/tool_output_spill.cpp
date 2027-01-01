#include "minimal/tools/tool_output_spill.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/tools/policy.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::tools {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kSpillDirName = "tool-output";

// A name for a spill whose call has no tool_use_id (tests, internal calls):
// unique within the process and sortable by creation.
std::string UniqueName() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    return "out-" + std::to_string(now) + "-" + std::to_string(counter.fetch_add(1)) + ".txt";
}

// Only a plain file name: a tool_use_id is backend-issued, and a crafted one
// must not walk out of the session dir.
std::string SafeName(std::string name) {
    if (name.empty()) return UniqueName();
    for (char& c : name) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!plain) c = '_';
    }
    if (name.front() == '.') name.front() = '_';
    for (auto dots = name.find(".."); dots != std::string::npos; dots = name.find("..", dots)) {
        name[dots] = '_';
    }
    return name;
}

// Spill files a writer still has open, process-wide: a background task's
// spill stays open for as long as the task runs, and is often the oldest
// file in its session dir by far. Never destroyed: a detached watcher may
// finish its spill while the process exits.
struct OpenSpills {
    std::mutex mu;
    std::set<fs::path> paths;
};
OpenSpills& OpenSpillFiles() {
    static auto* const spills = new OpenSpills;
    return *spills;
}

// Keeps the newest kSpillKeepPerSession regular files, and always `keep` --
// the file just finished, which its result is about to name -- and every
// file still open: by mtime alone, a long task's spill was deleted by its own
// Finish or another spill's, and its result named a file that was gone. Best
// effort: a racing prune or an unreadable entry costs nothing but a stale file.
void Prune(const fs::path& dir, const std::string& keep) {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    OpenSpills& open_spills = OpenSpillFiles();
    std::lock_guard<std::mutex> lock(open_spills.mu);
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec)) continue;
        if (it->path().filename() == keep || open_spills.paths.count(it->path()) != 0) continue;
        files.emplace_back(it->last_write_time(entry_ec), it->path());
    }
    // `keep` takes one of the kept places.
    const std::size_t keep_others = kSpillKeepPerSession - 1;
    if (files.size() <= keep_others) return;
    std::sort(files.begin(), files.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = keep_others; i < files.size(); ++i) {
        fs::remove(files[i].second, ec);
    }
}

// Whether `path` is itself a symlink. The spill path's own components under
// the project root (.minimal, tool-output, the session dir) must not be: one a
// checkout planted there routed the 0600 output -- and the truncating open --
// to wherever it points, outside the project. Checked, not locked: a process
// racing the check is not the threat (path_confinement.hpp).
bool IsSymlink(const fs::path& path) {
    std::error_code ec;
    return fs::is_symlink(fs::symlink_status(path, ec));
}

}  // namespace

fs::path ToolOutputDir(const fs::path& project_root, const std::string& session_id) {
    fs::path dir = common::ProjectLocalDir(project_root) / kSpillDirName;
    if (!session_id.empty()) dir /= SafeName(session_id);
    return dir;
}

std::string HeadTail(std::string_view text, std::size_t cap) {
    if (text.size() <= cap) return std::string(text);
    const std::size_t head_end = common::Utf8FloorToBoundary(text, cap / 4);
    const std::size_t tail_start = common::Utf8CeilToBoundary(text, text.size() - (cap - cap / 4));
    const std::string marker =
        "\n[... " + std::to_string(tail_start - head_end) + " bytes omitted ...]\n";
    std::string out;
    out.reserve(head_end + marker.size() + (text.size() - tail_start));
    out.append(text.substr(0, head_end));
    out += marker;
    out.append(text.substr(tail_start));
    return out;
}

ToolOutputSpill::ToolOutputSpill(fs::path project_root, std::string session_id, std::string name)
    : project_root_(std::move(project_root)),
      session_id_(std::move(session_id)),
      name_(SafeName(std::move(name))) {}

ToolOutputSpill ToolOutputSpill::For(const ToolContext& ctx) {
    return ToolOutputSpill(ctx.project_root, ctx.session_id,
                           ctx.tool_use_id.empty() ? std::string() : ctx.tool_use_id + ".txt");
}

ToolOutputSpill::ToolOutputSpill(ToolOutputSpill&& other) noexcept
    : project_root_(std::move(other.project_root_)),
      session_id_(std::move(other.session_id_)),
      name_(std::move(other.name_)),
      file_(std::exchange(other.file_, nullptr)),
      started_(other.started_),
      dir_trusted_(other.dir_trusted_),
      finished_(std::exchange(other.finished_, true)),
      truncated_(other.truncated_),
      written_(other.written_),
      tail_(std::move(other.tail_)),
      error_(std::move(other.error_)) {}

ToolOutputSpill::~ToolOutputSpill() { Finish(); }

bool ToolOutputSpill::Open() {
    started_ = true;
    if (project_root_.empty()) {
        error_ = "no project root to save it under";
        return false;
    }
    const fs::path root = common::ProjectLocalDir(project_root_) / kSpillDirName;
    const fs::path dir = ToolOutputDir(project_root_, session_id_);
    for (const fs::path& own : {common::ProjectLocalDir(project_root_), root, dir}) {
        if (IsSymlink(own)) {
            error_ = own.string() + " is a symlink";
            return false;
        }
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) {
        error_ = "cannot create " + dir.string() + ": " + ec.message();
        return false;
    }
    dir_trusted_ = true;
    // Scoped to tool-output/ alone: spills never show in git status, and a
    // project that tracks other .minimal/ content keeps tracking it.
    const fs::path ignore = root / ".gitignore";
    if (!fs::exists(ignore, ec)) (void)common::write_file(ignore, "*\n");

    // 0600: tool output can carry whatever the command printed, secrets
    // included; the spill is for this user's model, not the group.
    const fs::path path = dir / name_;
    // O_NOFOLLOW: the same planted link at the file itself.
    const int fd =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        error_ = "cannot open " + path.string() + ": " + std::strerror(errno);
        return false;
    }
    file_ = ::fdopen(fd, "wb");
    if (file_ == nullptr) {
        error_ = std::string("fdopen: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }
    OpenSpills& open_spills = OpenSpillFiles();
    std::lock_guard<std::mutex> lock(open_spills.mu);
    open_spills.paths.insert(path);
    return true;
}

bool ToolOutputSpill::Append(std::string_view chunk) {
    if (finished_) return false;
    if (!started_ && !Open()) return false;
    if (!error_.empty()) return false;
    if (chunk.empty() || truncated_) return true;
    const auto write = [this](std::string_view bytes) {
        if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size()) {
            error_ = std::string("write failed: ") + std::strerror(errno);
            return false;
        }
        written_ += bytes.size();
        tail_ += bytes.substr(bytes.size() - std::min(bytes.size(), kSpillTailBytes));
        if (tail_.size() > kSpillTailBytes) tail_.erase(0, tail_.size() - kSpillTailBytes);
        return true;
    };
    const std::size_t room = kSpillMaxBytes - written_;
    if (chunk.size() <= room) return write(chunk);
    // Cut on a character boundary, so the file stays valid UTF-8 for read.
    truncated_ = true;
    std::size_t cut = common::Utf8FloorToBoundary(chunk, room);
    // A character the file already began: finished from this chunk when it
    // holds the rest (up to 3 bytes past the ceiling), else its begun bytes
    // come off the file -- never a torn character before the marker.
    std::size_t begun = 0;
    std::size_t owed = 0;
    for (std::size_t back = 1; back <= tail_.size(); ++back) {
        const char c = tail_[tail_.size() - back];
        if (common::IsUtf8Continuation(c)) continue;
        const std::size_t length = common::Utf8LeadLength(c);
        if (length > back) {
            begun = back;
            owed = length - back;
        }
        break;
    }
    if (owed > 0) {
        std::size_t carried = 0;
        while (carried < owed && carried < chunk.size() &&
               common::IsUtf8Continuation(chunk[carried])) {
            ++carried;
        }
        if (carried == owed) {
            cut = std::max(cut, owed);
        } else {
            if (std::fflush(file_) != 0 ||
                ::ftruncate(::fileno(file_), static_cast<off_t>(written_ - begun)) != 0 ||
                std::fseek(file_, 0, SEEK_END) != 0) {
                error_ = std::string("cut failed: ") + std::strerror(errno);
                return false;
            }
            written_ -= begun;
            cut = 0;
        }
    }
    return write(chunk.substr(0, cut)) &&
           write("\n[... the rest of the output was not saved: the file stops at " +
                 std::to_string(kSpillMaxBytes) + " bytes ...]\n");
}

void ToolOutputSpill::Finish() {
    if (finished_) return;
    finished_ = true;
    if (file_ != nullptr) {
        if (std::fclose(file_) != 0 && error_.empty()) {
            error_ = std::string("close failed: ") + std::strerror(errno);
        }
        file_ = nullptr;
        OpenSpills& open_spills = OpenSpillFiles();
        std::lock_guard<std::mutex> lock(open_spills.mu);
        open_spills.paths.erase(ToolOutputDir(project_root_, session_id_) / name_);
    }
    // No root, no dir of this spill's: ToolOutputDir would be relative, and
    // the prune would delete the newest-but-N files under the server's cwd.
    if (dir_trusted_) Prune(ToolOutputDir(project_root_, session_id_), name_);
}

bool ToolOutputSpill::AdoptExisting() {
    if (started_) return false;
    std::error_code ec;
    const fs::path path = ToolOutputDir(project_root_, session_id_) / name_;
    // Open's rule: a file reached through a planted link is not this
    // session's to name.
    if (project_root_.empty()) return false;
    const fs::path root = common::ProjectLocalDir(project_root_) / kSpillDirName;
    for (const fs::path& own : {common::ProjectLocalDir(project_root_), root,
                                ToolOutputDir(project_root_, session_id_), path}) {
        if (IsSymlink(own)) return false;
    }
    if (!fs::is_regular_file(path, ec)) return false;
    started_ = true;
    finished_ = true;
    // A file past the ceiling was cut there (its note makes it longer): the
    // Note must not call it the full output.
    const auto size = fs::file_size(path, ec);
    truncated_ = !ec && size > kSpillMaxBytes;
    return true;
}

std::string ToolOutputSpill::RelativePath() const {
    return (ToolOutputDir(fs::path(), session_id_) / name_).generic_string();
}

std::string ToolOutputSpill::Note(std::size_t shown, std::size_t total) const {
    std::string note = "[Output cut to " + std::to_string(shown) + " of " +
                       std::to_string(total) + " bytes (the start and the end). ";
    if (ok()) {
        note += std::string(truncated_ ? "The output's first " + std::to_string(kSpillMaxBytes) +
                                             " bytes are saved at "
                                       : "The full output is saved at ") +
                RelativePath() + " -- use read (offset/limit) or grep on it rather than re-running.]";
    } else {
        note += "Saving the full output failed (" + (error_.empty() ? "not written" : error_) +
                ") -- re-run with narrower output (head, tail, grep) if you need more.]";
    }
    return note;
}

std::string CapWithSpill(std::string text, std::size_t cap, ToolOutputSpill& spill) {
    if (text.size() <= cap) return text;
    const std::size_t total = text.size();
    spill.Append(text);
    spill.Finish();
    return HeadTail(text, cap) + "\n" + spill.Note(cap, total);
}

}  // namespace minimal::tools
