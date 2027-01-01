#include "line_diff.hpp"
#include "policy.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>

namespace minimal::tools_fs {
namespace {

constexpr int kContextLines = 3;  // NOLINT(readability-magic-numbers): diff -u's context

// kSkip stands for `skip` equal lines no hunk shows: the middle of a run
// longer than two contexts. One Edit per equal line made a file of millions
// of short lines, changed at both ends, cost hundreds of MB for two hunks.
enum class Op : char { kEqual = ' ', kDelete = '-', kInsert = '+', kSkip = '~' };

struct Edit {
    Op op;
    std::string_view text;
    std::size_t skip = 0;
};

// A line plus whether it carried a '\n'. Only a file's last line can lack
// one, and comparing the flag too is what makes a change to the final
// newline alone -- invisible in the text -- still a changed line in the
// diff, instead of an empty hunk list for an edit that did change bytes.
struct Line {
    std::string_view text;
    bool terminated = true;
    bool operator==(const Line& other) const {
        return text == other.text && terminated == other.terminated;
    }
    bool operator!=(const Line& other) const { return !(*this == other); }
};

using Lines = std::vector<Line>;
using LineSpan = std::span<const Line>;

Lines ToLines(std::string_view text) {
    Lines lines;
    for (const auto line : SplitLines(text)) lines.push_back({line, true});
    if (!lines.empty() && text.back() != '\n') lines.back().terminated = false;
    return lines;
}

bool LooksBinary(std::string_view text) { return text.find('\0') != std::string_view::npos; }

// Appends a[begin, end) as equal lines, last first (Backtrack builds the
// script reversed), its middle collapsed to one kSkip when no hunk can show it.
void PushEqualRunReversed(std::vector<Edit>& out, LineSpan a, int begin, int end) {
    if (end - begin > 2 * kContextLines + 1) {
        for (int i = end - 1; i >= end - kContextLines; --i) out.push_back({Op::kEqual, a[i].text});
        out.push_back({Op::kSkip, {}, static_cast<std::size_t>(end - begin - 2 * kContextLines)});
        end = begin + kContextLines;
    }
    for (int i = end - 1; i >= begin; --i) out.push_back({Op::kEqual, a[i].text});
}

// trace[d] is V before step d, sliced to k in [-(d+1), d+1].
std::vector<Edit> Backtrack(const std::vector<std::vector<int>>& trace, LineSpan a,
                            LineSpan b) {
    std::vector<Edit> reversed;
    int x = static_cast<int>(a.size());
    int y = static_cast<int>(b.size());
    for (int d = static_cast<int>(trace.size()) - 1; d >= 0; --d) {
        const auto& v = trace[d];
        const auto at = [&v, d](int k) { return v[k + d + 1]; };
        const int k = x - y;
        const int prev_k = (k == -d || (k != d && at(k - 1) < at(k + 1))) ? k + 1 : k - 1;
        const int prev_x = at(prev_k);
        const int prev_y = prev_x - prev_k;
        const int run = std::max(0, std::min(x - prev_x, y - prev_y));
        PushEqualRunReversed(reversed, a, x - run, x);
        x -= run;
        y -= run;
        if (d > 0) {
            if (x == prev_x) {
                reversed.push_back({Op::kInsert, b[y - 1].text});
            } else {
                reversed.push_back({Op::kDelete, a[x - 1].text});
            }
        }
        x = prev_x;
        y = prev_y;
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
}

// Myers' O(ND) shortest edit script; nullopt past kMaxDiffEditDistance.
std::optional<std::vector<Edit>> Myers(LineSpan a, LineSpan b) {
    const int n = static_cast<int>(a.size());
    const int m = static_cast<int>(b.size());
    const int max_d = std::min(n + m, kMaxDiffEditDistance);
    const int offset = max_d + 1;
    std::vector<int> v(static_cast<std::size_t>(2 * max_d + 3), 0);
    std::vector<std::vector<int>> trace;
    for (int d = 0; d <= max_d; ++d) {
        trace.emplace_back(v.begin() + (offset - d - 1), v.begin() + (offset + d + 2));
        for (int k = -d; k <= d; k += 2) {
            int x = (k == -d || (k != d && v[offset + k - 1] < v[offset + k + 1]))
                        ? v[offset + k + 1]
                        : v[offset + k - 1] + 1;
            int y = x - k;
            while (x < n && y < m && a[x] == b[y]) {
                ++x;
                ++y;
            }
            v[offset + k] = x;
            if (x >= n && y >= m) return Backtrack(trace, a, b);
        }
    }
    return std::nullopt;
}

// The edit script from line `skipped` on (both sides share that many leading
// lines no hunk shows).
struct Script {
    std::vector<Edit> edits;
    int skipped = 0;
};

std::optional<Script> Diff(const Lines& a, const Lines& b) {
    // Trimming the common prefix/suffix first keeps D (and Myers' cost) to
    // the size of the actual change, which for an edit is a few lines.
    std::size_t prefix = 0;
    while (prefix < a.size() && prefix < b.size() && a[prefix] == b[prefix]) ++prefix;
    std::size_t suffix = 0;
    while (suffix < a.size() - prefix && suffix < b.size() - prefix &&
           a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) {
        ++suffix;
    }
    // Views, not copies, and of the shared lines only what a hunk's context
    // can show: an edit to a file of millions of short lines built copies
    // and an edit per line it never displayed.
    const LineSpan a_mid(a.data() + prefix, a.size() - prefix - suffix);
    const LineSpan b_mid(b.data() + prefix, b.size() - prefix - suffix);
    const std::size_t lead = std::min<std::size_t>(prefix, kContextLines);
    const std::size_t trail = std::min<std::size_t>(suffix, kContextLines);

    Script script;
    script.skipped = static_cast<int>(prefix - lead);
    std::vector<Edit>& edits = script.edits;
    for (std::size_t i = prefix - lead; i < prefix; ++i) edits.push_back({Op::kEqual, a[i].text});
    if (a_mid.empty() || b_mid.empty()) {
        // Pure insertion or deletion (a created file included): no search
        // needed. Its one hunk holds every line, so past the cap Hunks would
        // drop it: say so before building an edit per line.
        if (a_mid.size() + b_mid.size() > kMaxDiffHunkLines) return std::nullopt;
        for (const auto& line : a_mid) edits.push_back({Op::kDelete, line.text});
        for (const auto& line : b_mid) edits.push_back({Op::kInsert, line.text});
    } else {
        auto middle = Myers(a_mid, b_mid);
        if (!middle) return std::nullopt;
        edits.insert(edits.end(), middle->begin(), middle->end());
    }
    for (std::size_t i = a.size() - suffix; i < a.size() - suffix + trail; ++i) {
        edits.push_back({Op::kEqual, a[i].text});
    }
    return script;
}

// The bytes both texts share as whole lines, at either end, minus the
// context lines a hunk shows: [begin, size - tail) of each text is what is
// split and diffed, and `lines_before` the lines skipped ahead of `begin`.
struct Region {
    std::size_t begin = 0;
    std::size_t old_tail = 0;
    std::size_t new_tail = 0;
    int lines_before = 0;
};

Region ChangedRegion(std::string_view a, std::string_view b) {
    const std::size_t shorter = std::min(a.size(), b.size());
    std::size_t same = 0;
    while (same < shorter && a[same] == b[same]) ++same;
    // A shared prefix ends at a line's end: the line the first difference is
    // in differs.
    const std::size_t newline = same == 0 ? std::string_view::npos : a.rfind('\n', same - 1);
    std::size_t prefix = newline == std::string_view::npos ? 0 : newline + 1;

    // The suffix may not reach into the prefix's bytes, and starts where a
    // line starts in both texts.
    std::size_t suffix = 0;
    while (suffix < shorter - same && a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix]) {
        ++suffix;
    }
    const auto line_start = [](std::string_view text, std::size_t at) {
        return at == 0 || text[at - 1] == '\n';
    };
    if (suffix > 0 &&
        !(line_start(a, a.size() - suffix) && line_start(b, b.size() - suffix))) {
        const std::size_t first = a.find('\n', a.size() - suffix);
        suffix = first == std::string_view::npos ? 0 : a.size() - first - 1;
    }

    // Keep the context lines on both sides in the region.
    for (int i = 0; i < kContextLines && prefix > 0; ++i) {
        const std::size_t before = prefix < 2 ? std::string_view::npos : a.rfind('\n', prefix - 2);
        prefix = before == std::string_view::npos ? 0 : before + 1;
    }
    for (int i = 0; i < kContextLines && suffix > 0; ++i) {
        const std::size_t end = a.find('\n', a.size() - suffix);
        suffix = end == std::string_view::npos ? 0 : a.size() - end - 1;
    }

    Region region;
    region.begin = prefix;
    region.old_tail = suffix;
    region.new_tail = suffix;
    region.lines_before = static_cast<int>(std::count(a.begin(), a.begin() + prefix, '\n'));
    return region;
}

nlohmann::json Hunks(const Script& script) {
    const std::vector<Edit>& edits = script.edits;
    const int total = static_cast<int>(edits.size());
    std::vector<int> old_before(static_cast<std::size_t>(total) + 1, script.skipped);
    std::vector<int> new_before(static_cast<std::size_t>(total) + 1, script.skipped);
    for (int i = 0; i < total; ++i) {
        const int skip = static_cast<int>(edits[i].skip);
        old_before[i + 1] = old_before[i] + (edits[i].op == Op::kSkip     ? skip
                                             : edits[i].op != Op::kInsert ? 1
                                                                          : 0);
        new_before[i + 1] = new_before[i] + (edits[i].op == Op::kSkip     ? skip
                                             : edits[i].op != Op::kDelete ? 1
                                                                          : 0);
    }

    nlohmann::json hunks = nlohmann::json::array();
    std::size_t emitted = 0;
    std::size_t emitted_bytes = 0;
    const auto unchanged = [&edits](int i) {
        return edits[i].op == Op::kEqual || edits[i].op == Op::kSkip;
    };
    int idx = 0;
    while (idx < total) {
        while (idx < total && unchanged(idx)) ++idx;
        if (idx >= total) break;
        int last_change = idx;
        for (int j = idx; j < total; ++j) {
            if (!unchanged(j)) {
                last_change = j;
            } else if (edits[j].op == Op::kSkip || j - last_change > 2 * kContextLines) {
                break;   // the next change's context no longer touches this one's
            }
        }
        const int start = std::max(0, idx - kContextLines);
        const int end = std::min(total, last_change + kContextLines + 1);

        const int old_count = old_before[end] - old_before[start];
        const int new_count = new_before[end] - new_before[start];
        // Capped BEFORE this hunk's lines are materialized: past the cap the
        // whole payload is dropped anyway, so building it first was waste.
        emitted += static_cast<std::size_t>(end - start);
        if (emitted > kMaxDiffHunkLines) return nullptr;
        // ...and by bytes: a one-character change to a minified one-line
        // file is one line, but two copies of megabytes of it.
        for (int i = start; i < end; ++i) emitted_bytes += edits[i].text.size();
        if (emitted_bytes > kMaxDiffHunkBytes) return nullptr;
        nlohmann::json lines = nlohmann::json::array();
        for (int i = start; i < end; ++i) {
            lines.push_back({{"op", std::string(1, static_cast<char>(edits[i].op))},
                             {"text", std::string(edits[i].text)}});
        }
        // Unified-diff convention: an empty side's start is the line BEFORE it.
        hunks.push_back({{"old_start", old_before[start] + (old_count > 0 ? 1 : 0)},
                         {"old_count", old_count},
                         {"new_start", new_before[start] + (new_count > 0 ? 1 : 0)},
                         {"new_count", new_count},
                         {"lines", std::move(lines)}});
        idx = end;
    }
    return hunks;
}

}  // namespace

std::vector<std::string_view> SplitLines(std::string_view text) {
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t newline = text.find('\n', pos);
        if (newline == std::string_view::npos) {
            lines.push_back(text.substr(pos));
            break;
        }
        lines.push_back(text.substr(pos, newline - pos));
        pos = newline + 1;
    }
    return lines;
}

nlohmann::json DiffDisplay(std::string_view path, std::string_view old_text,
                           std::string_view new_text, bool created) {
    if (LooksBinary(old_text) || LooksBinary(new_text)) return nullptr;
    // Only the changed region and its context are split into lines: an edit
    // to a file of millions of short lines split both whole copies first.
    const Region region = ChangedRegion(old_text, new_text);
    const std::string_view old_region =
        old_text.substr(region.begin, old_text.size() - region.begin - region.old_tail);
    const std::string_view new_region =
        new_text.substr(region.begin, new_text.size() - region.begin - region.new_tail);
    // Counted before the lines are split: a region of millions of short lines
    // is a Line per line on each side, built only to be too large to show.
    const auto line_count = [](std::string_view text) {
        return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
    };
    if (line_count(old_region) > kMaxDiffRegionLines ||
        line_count(new_region) > kMaxDiffRegionLines) {
        return nullptr;
    }
    auto edits = Diff(ToLines(old_region), ToLines(new_region));
    if (!edits) return nullptr;
    edits->skipped += region.lines_before;
    auto hunks = Hunks(*edits);
    if (hunks.is_null()) return nullptr;
    return {{"kind", "diff"},
            {"path", std::string(path)},
            {"created", created},
            {"hunks", std::move(hunks)}};
}

}  // namespace minimal::tools_fs
