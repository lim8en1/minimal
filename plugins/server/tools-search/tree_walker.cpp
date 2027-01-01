#include "tree_walker.hpp"

#include <algorithm>
#include <cerrno>
#include <optional>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "minimal/common/policy.hpp"
#include "minimal/common/units.hpp"
#include "policy.hpp"

namespace minimal::tools_search {
namespace {

bool DeadlineExceeded(const WalkOptions& options,
                      const std::chrono::steady_clock::time_point& start) {
    if (options.timeout == std::chrono::steady_clock::duration{0}) return false;
    return std::chrono::steady_clock::now() - start >= options.timeout;
}

// st_mtime at full resolution; the field's name is the one platform split.
std::int64_t MtimeNs(const struct stat& st) {
#if defined(__APPLE__)
    const auto& ts = st.st_mtimespec;
#else
    const auto& ts = st.st_mtim;
#endif
    return std::chrono::nanoseconds(std::chrono::seconds(ts.tv_sec) +
                                    std::chrono::nanoseconds(ts.tv_nsec))
        .count();
}

// Component-wise, not a string prefix: "/foo/ba" is not an ancestor of
// "/foo/bar" even though the raw string is a prefix of it.
bool IsAncestorOf(const std::filesystem::path& ancestor, const std::filesystem::path& descendant) {
    auto a = ancestor.begin();
    auto d = descendant.begin();
    for (; a != ancestor.end(); ++a, ++d) {
        if (d == descendant.end() || *d != *a) return false;
    }
    return true;
}

// The walk's allocation ceilings (kMaxWalkDepth, kMaxDirEntries) are
// disclosed via WalkStats, never silent.

// .gitignore read bound. The read used to be an unbounded
// istreambuf_iterator slurp: a generated ignore file of arbitrary size was
// materialized whole before parsing. Rules past the cap simply do not apply
// (the same degradation as one untranslatable line), never a walk failure
// (kMaxGitignoreBytes).

// The walk state. Three conditions stop a walk -- cancellation, timeout, and
// the callback's own "I have enough" -- and they are kept apart only so the
// stats can report WHICH one fired; every one of them means "stop and unwind
// now", so one flag drives the ITERATION. The traversal is an explicit-stack
// DFS: the recursive WalkDir put one C++ frame per directory level with no
// depth bound -- a loop of mkdir+cd through the bash tool builds trees deeper
// than any worker stack, and the overflow is a SIGSEGV no guard catches.
struct State {
    const WalkOptions& options;
    const std::function<bool(const WalkEntry&)>& cb;
    std::chrono::steady_clock::time_point start;
    GitignoreStack ignore_stack;  // one set per .gitignore on the walked path

    enum class Stop { kNone, kCancelled, kTimedOut, kLimit };
    Stop stop = Stop::kNone;

    bool stopping() const { return stop != Stop::kNone; }

    WalkStats Finish() && {
        WalkStats stats = stats_;  // the counters travel with the flags
        stats.cancelled = stop == Stop::kCancelled;
        stats.timed_out = stop == Stop::kTimedOut;
        stats.limit_stopped = stop == Stop::kLimit;
        return stats;
    }

    // Returns false only when the walk must stop. Reports one entry.
    bool Report(const WalkEntry& entry) {
        if (cb(entry)) return true;
        stop = Stop::kLimit;
        return false;
    }

    // Reads and parses `dir`'s .gitignore, pushing it onto the stack at the
    // depth of `rel` ("" is the walk root itself, depth 0). Returns true when
    // a set was pushed -- the caller owns the matching Pop via Frame::pushed.
    // Each .gitignore is pushed exactly ONCE by this path: an earlier shape
    // also pushed the root's from WalkTree, and the duplicate (recorded at
    // depth 1 vs. this depth 0) made an anchored `/build` match `sub/build`.
    // Cancel/deadline are checked BEFORE the read, like every other
    // per-directory step -- ignore-file parsing must not be an
    // uninterruptible island inside the walk -- and the read is bounded by
    // kMaxGitignoreBytes.
    bool PushGitignore(const std::filesystem::path& dir, const std::string& rel) {
        auto set = LoadGitignore(dir);
        if (!set) return false;
        const int depth =
            rel.empty() ? 0
                        : static_cast<int>(std::count(rel.begin(), rel.end(), '/')) + 1;
        ignore_stack.Push(depth, std::move(*set));
        return true;
    }

    // `dir`'s parsed .gitignore; nullopt when it has none (or the walk must
    // stop -- `stop` says which).
    std::optional<GitignoreSet> LoadGitignore(const std::filesystem::path& dir) {
        if (options.is_cancelled && options.is_cancelled()) {
            stop = Stop::kCancelled;
            return std::nullopt;
        }
        if (DeadlineExceeded(options, start)) {
            stop = Stop::kTimedOut;
            return std::nullopt;
        }
        std::error_code gi_ec;
        const auto gitignore = dir / ".gitignore";
        // symlink_status: the walk never follows a symlink, and a symlinked
        // .gitignore would read (and apply) a file from anywhere.
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(gitignore, gi_ec)) ||
            gi_ec) {
            return std::nullopt;
        }
        // Opened as grep opens a file, not by an ifstream: a symlink or FIFO
        // swapped in after the check above is refused at open (O_NOFOLLOW,
        // and O_NONBLOCK so a FIFO cannot block the walk past its deadline),
        // and the fstat judges what was actually opened.
        const int fd = ::open(gitignore.c_str(),
                              O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
        if (fd < 0) return std::nullopt;
        struct Closer {
            int fd;
            ~Closer() { ::close(fd); }
        } closer{fd};
        struct stat opened {};
        if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)) return std::nullopt;
        // A bounded read: one byte past the cap says the file was cut.
        std::string content;
        char chunk[common::kReadChunkBytes];
        while (content.size() <= kMaxGitignoreBytes) {
            const ssize_t got = ::read(fd, chunk, sizeof(chunk));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            content.append(chunk, static_cast<std::size_t>(got));
        }
        if (content.size() > kMaxGitignoreBytes) {
            // Cut at the cap: the last line is a fragment of a rule, and
            // `dist/generated/` cut to `dist` would ignore all of dist.
            content.resize(kMaxGitignoreBytes);
            const auto last_newline = content.rfind('\n');
            content.resize(last_newline == std::string::npos ? 0 : last_newline + 1);
        }
        return GitignoreSet::Parse(content);
    }

    // The .gitignore files between `boundary` (inclusive) and `walk_root`
    // (exclusive), pushed farthest first, each carrying the walk root's path
    // below its own directory as its match base. Farthest first, nearest
    // last: IsIgnored gives a LATER entry precedence over an earlier one, so
    // a closer ancestor's rules override a farther one's, and the walk
    // root's own .gitignore (pushed next, by the normal Walk flow) overrides
    // all of them -- git's closer-wins precedence, preserved.
    //
    // When an ancestor set ignores the walk root or a directory on the way
    // down to it, the model asked for an ignored tree BY NAME: nothing is
    // pushed, so the tree is searched as asked (with its own rules) rather
    // than coming back empty because everything in it is ignored.
    void PushAncestorGitignores(const std::filesystem::path& boundary,
                                const std::filesystem::path& walk_root) {
        std::vector<std::filesystem::path> ancestors;
        for (auto dir = walk_root.parent_path();; dir = dir.parent_path()) {
            ancestors.push_back(dir);
            if (dir == boundary) break;
        }
        std::reverse(ancestors.begin(), ancestors.end());

        // Each set beside the depth of its directory in `ancestors`.
        struct Loaded {
            GitignoreSet set;
            std::string below;  // the walk root, relative to the set's directory
            std::size_t depth;
        };
        std::vector<Loaded> sets;
        for (std::size_t depth = 0; depth < ancestors.size(); ++depth) {
            auto set = LoadGitignore(ancestors[depth]);
            if (stopping()) return;
            if (!set) continue;
            sets.push_back({std::move(*set),
                            walk_root.lexically_relative(ancestors[depth]).generic_string(),
                            depth});
        }
        // Every directory from just under the boundary down to the walk root,
        // judged by all the sets above it at once, the nearest deciding: a
        // farther `build/` that a nearer `!build/` re-includes is no
        // ignored tree. (Judged set by set, the farther one ended the check
        // before the nearer was read, and every ancestor rule was dropped.)
        for (std::size_t component = 1; component <= ancestors.size(); ++component) {
            std::optional<GitignoreSet::Verdict> verdict;
            for (auto it = sets.rbegin(); it != sets.rend() && !verdict; ++it) {
                if (it->depth >= component) continue;  // at or below this directory
                // This directory, relative to the set's: the first
                // (component - depth) parts of `below`.
                std::size_t end = std::string::npos;
                std::size_t from = 0;
                for (std::size_t part = 0; part < component - it->depth; ++part) {
                    end = it->below.find('/', from);
                    if (end == std::string::npos) break;
                    from = end + 1;
                }
                const std::string prefix =
                    end == std::string::npos ? it->below : it->below.substr(0, end);
                verdict = it->set.Match(prefix, /*is_dir=*/true);
            }
            if (verdict == GitignoreSet::Verdict::kIgnore) {
                return;  // explicitly-named ignored tree: no ancestor rules
            }
        }
        for (auto& loaded : sets) {
            ignore_stack.Push(0, std::move(loaded.set), loaded.below + "/");
        }
    }

    // One stack frame: a directory whose children are listed up-front, with
    // its own .gitignore already pushed.
    struct Frame {
        std::filesystem::path abs;
        std::string rel;
        bool pushed = false;  // our .gitignore sits on the stack; pop when done
        std::vector<std::filesystem::path> children;
        std::size_t next = 0;
    };

    // Lists `abs` into the frame: name-sorted (deterministic output -- a model
    // diffing two calls relies on it), cancellable and deadline-checked INSIDE
    // the listing (a million-entry directory used to materialize and sort
    // uninterruptibly), and capped at kMaxDirEntries -- the withheld remainder
    // is counted and disclosed, never silently dropped.
    Frame MakeFrame(const std::filesystem::path& abs, const std::string& rel) {
        Frame frame;
        frame.abs = abs;
        frame.rel = rel;

        // This directory's .gitignore is pushed BEFORE anything under it is
        // reported or listed against, exactly as the recursive shape ordered
        // it: a directory's rules govern its own report too. The root lands
        // here at depth 0 (PushGitignore's rel=="" branch) -- the same path
        // every other directory takes, so the depth semantics have one home.
        frame.pushed = PushGitignore(abs, rel);

        std::error_code iter_ec;
        std::filesystem::directory_iterator it(abs, iter_ec), end;
        if (iter_ec) {
            // Unreadable directory: counted, not fatal.
            stats_.skipped_errors += 1;
            return frame;
        }
        // A failing increment(ec) also moves the iterator to end, so the
        // error is read after each step, not at the top of the next pass
        // (where the loop condition would already have ended the listing).
        for (; it != end;) {
            if (options.is_cancelled && options.is_cancelled()) {
                stop = Stop::kCancelled;
                return frame;
            }
            if (DeadlineExceeded(options, start)) {
                stop = Stop::kTimedOut;
                return frame;
            }
            if (static_cast<int>(frame.children.size()) >= kMaxDirEntries) {
                // Count the withheld remainder cheaply -- names only, no stat.
                // increment(ec), never `++it`: the operator throws
                // filesystem_error on a read error, out of the whole walk.
                int withheld = 1;
                for (it.increment(iter_ec); !iter_ec && it != end; it.increment(iter_ec)) {
                    withheld += 1;
                    // Polled here too: the remainder of a huge directory is
                    // no quicker to count than to list. Stopped, the count
                    // so far is a lower bound like any other.
                    if (options.is_cancelled && options.is_cancelled()) {
                        stop = Stop::kCancelled;
                        break;
                    }
                    if (DeadlineExceeded(options, start)) {
                        stop = Stop::kTimedOut;
                        break;
                    }
                }
                stats_.skipped_entries += withheld;
                if (iter_ec) stats_.skipped_errors += 1;  // the remainder is a lower bound
                break;
            }
            frame.children.push_back(it->path());
            it.increment(iter_ec);
            if (iter_ec) {
                // Stopped being readable mid-listing; keep what we have.
                stats_.skipped_errors += 1;
                break;
            }
        }
        std::sort(frame.children.begin(), frame.children.end());
        return frame;
    }

    void Walk(const std::filesystem::path& root_abs, const std::string& root_rel) {
        std::vector<Frame> stack;
        stack.push_back(MakeFrame(root_abs, root_rel));
        if (stopping()) return;

        while (!stack.empty()) {
            if (stopping()) return;
            Frame& frame = stack.back();
            if (frame.next >= frame.children.size()) {
                if (frame.pushed) ignore_stack.Pop();
                stack.pop_back();
                continue;
            }
            if (options.is_cancelled && options.is_cancelled()) {
                stop = Stop::kCancelled;
                return;
            }
            if (DeadlineExceeded(options, start)) {
                stop = Stop::kTimedOut;
                return;
            }

            const auto path = frame.children[frame.next++];
            // ONE lstat per entry: it types the entry (without following a
            // symlink) and carries the size and mtime an entry needs -- the old
            // symlink_status + file_size (+ the glob tool's last_write_time)
            // was up to three syscalls per file on the hot path of every walk.
            struct stat st {};
            if (::lstat(path.c_str(), &st) != 0) {
                stats_.skipped_errors += 1;
                continue;
            }
            // Symlinks are never followed -- a symlinked directory is the
            // classic traversal loop, and a symlinked file can point outside
            // the search root. Sockets/fifos/devices are not search targets.
            if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
            const bool is_dir = S_ISDIR(st.st_mode);

            const auto filename = path.filename();
            // `.git` is skipped whatever it is: a DIRECTORY in a normal
            // checkout, but a plain FILE in a git worktree (containing
            // "gitdir: ...") -- walking it as a regular file reported
            // internal bookkeeping as a search result.
            if (filename == ".git" || filename == ".hg") continue;

            const std::string child_rel =
                frame.rel.empty() ? filename.generic_string()
                                  : frame.rel + "/" + filename.generic_string();
            if (options.admit && !options.admit(child_rel)) continue;

            // Directory prune: a directory the rules ignore is skipped
            // wholesale -- nothing below it is ever considered, which is also
            // what makes re-inclusion under an ignored directory impossible
            // (git's own behaviour).
            if (ignore_stack.IsIgnored(child_rel, is_dir)) continue;

            if (is_dir) {
                if (!Report(WalkEntry{path, child_rel, true, 0, MtimeNs(st)})) return;
                stats_.dirs_seen += 1;
                if (static_cast<int>(stack.size()) >= kMaxWalkDepth) {
                    stats_.skipped_deep += 1;
                    continue;
                }
                Frame child = MakeFrame(path, child_rel);
                if (stopping()) {
                    if (child.pushed) ignore_stack.Pop();
                    return;
                }
                stack.push_back(std::move(child));
                continue;
            }

            const auto size = static_cast<std::uintmax_t>(st.st_size);
            if (options.max_file_bytes > 0 &&
                static_cast<std::int64_t>(size) > options.max_file_bytes) {
                stats_.skipped_oversize += 1;
                continue;
            }

            if (!Report(WalkEntry{path, child_rel, false, size, MtimeNs(st)})) return;
            stats_.files_seen += 1;
        }
    }

    WalkStats stats_;
};

}  // namespace

WalkStats WalkTree(const std::filesystem::path& root, const WalkOptions& options,
                   const std::function<bool(const WalkEntry&)>& cb) {
    State state{options, cb, std::chrono::steady_clock::now(), {}, State::Stop::kNone, {}};

    std::error_code ec;
    const auto status = std::filesystem::symlink_status(root, ec);
    if (ec || status.type() == std::filesystem::file_type::symlink) {
        // Same rule as inside the walk: the root itself is never followed
        // through a symlink. A missing/unreadable root is a skipped error.
        if (ec) state.stats_.skipped_errors += 1;
        return std::move(state).Finish();
    }

    if (status.type() == std::filesystem::file_type::directory) {
        if (!options.boundary_root.empty()) {
            std::error_code canon_ec;
            const auto boundary = std::filesystem::weakly_canonical(options.boundary_root, canon_ec);
            const auto walk_root =
                canon_ec ? root : std::filesystem::weakly_canonical(root, canon_ec);
            if (!canon_ec && boundary != walk_root && IsAncestorOf(boundary, walk_root)) {
                state.PushAncestorGitignores(boundary, walk_root);
                if (state.stopping()) return std::move(state).Finish();
            }
        }
        // The root's .gitignore is pushed by MakeFrame (via PushGitignore) at
        // depth 0, along with every other directory's -- pushing it here as
        // well recorded the same file twice, and the depth-1 duplicate made
        // anchored root patterns leak into subdirectories.
        state.Walk(root, "");
    } else if (status.type() == std::filesystem::file_type::regular) {
        // The root is itself a file: report it and nothing else.
        struct stat st {};
        if (::lstat(root.c_str(), &st) != 0) {
            state.stats_.skipped_errors += 1;
        } else if (options.max_file_bytes > 0 &&
                   static_cast<std::int64_t>(st.st_size) > options.max_file_bytes) {
            state.stats_.skipped_oversize += 1;
        } else {
            state.Report(WalkEntry{root, root.filename().generic_string(), false,
                                   static_cast<std::uintmax_t>(st.st_size), MtimeNs(st)});
            if (!state.stopping()) state.stats_.files_seen += 1;
        }
    }

    return std::move(state).Finish();
}

std::string OutputPathPrefix(const tools::ConfineResult& resolved, bool root_is_dir) {
    if (!resolved.ok || !resolved.outside_project_root) {
        return tools::ProjectRelativePrefix(resolved, root_is_dir);
    }
    const auto dir = root_is_dir ? resolved.absolute_path : resolved.absolute_path.parent_path();
    std::string prefix = dir.generic_string();
    if (prefix.empty() || prefix.back() != '/') prefix += '/';
    return prefix;
}

std::string DisclosedSearchRoot(const std::filesystem::path& project_root,
                                const std::string& typed) {
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(project_root, ec);
    if (ec) return typed;
    const auto resolved = tools::confine(project_root, typed, /*must_exist=*/false);
    if (!resolved.ok) return typed;
    auto direct = (root / std::filesystem::path(typed)).lexically_normal();
    if (!direct.has_filename() && direct.has_parent_path()) direct = direct.parent_path();
    // A `..` names a place only relative to the project: spelled out even
    // when no link is on the way, as the doc above promises.
    const std::filesystem::path typed_path(typed);
    const bool climbs = std::any_of(typed_path.begin(), typed_path.end(),
                                    [](const std::filesystem::path& part) { return part == ".."; });
    if (resolved.absolute_path == direct && !climbs) return typed;
    return typed + " (resolves to " + resolved.absolute_path.string() + ")";
}

}  // namespace minimal::tools_search
