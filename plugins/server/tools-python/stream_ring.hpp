#pragma once

// The live-output ring for a running request: what `python_output` reads when
// the model polls a background task. Shaped like the shared sidecar
// CappedBuffer (head+tail, because a long log's first error and final status
// both matter) but with a different JOB and therefore a different interface:
// CappedBuffer persists a finished capture into a ToolResultBlock, while this
// one answers RANDOM-RANGE reads (`read:N:M` paging) over a still-growing
// stream with absolute byte offsets.
//
// Boundedness contract: head_cap + 2 * tail_cap per RUNNING request, period
// (the tail compacts lazily, see Append). Only
// the running request has a ring (the FIFO driver means at most one), the
// ring is discarded on completion (the capped per-request capture that rides
// the response line is the authoritative record), and nothing here grows with
// stream volume: everything past the head window and outside the tail window
// is DROPPED, reported as gap markers/lost counts rather than spilled
// anywhere. A future disk-spill backend slots in behind the same interface.
//
// NOT thread-safe: callers (the reader thread appending, tools reading)
// serialize on the interpreter mutex.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minimal::tools_python {

class StreamRing {
public:
    StreamRing(std::size_t head_cap, std::size_t tail_cap)
        : head_cap_(head_cap), tail_cap_(tail_cap) {}

    void Append(std::string_view chunk) {
        if (chunk.empty()) return;
        total_ += chunk.size();
        // Head: the first head_cap bytes, frozen once full.
        if (head_.size() < head_cap_) {
            const auto take = std::min<std::size_t>(head_cap_ - head_.size(), chunk.size());
            head_.append(chunk.substr(0, take));
            chunk.remove_prefix(take);
        }
        if (chunk.empty()) return;
        // Tail: the last tail_cap bytes, overwrite-oldest.
        if (chunk.size() >= tail_cap_) {
            tail_.assign(chunk.substr(chunk.size() - tail_cap_));
            tail_dropped_ = 0;
            return;
        }
        tail_.append(chunk);
        const auto retained = tail_.size() - tail_dropped_;
        if (retained > tail_cap_) tail_dropped_ += retained - tail_cap_;
        // Dropped bytes are only marked, and compacted away once a whole
        // window's worth has piled up: erasing on every chunk memmoved the
        // full window per append (~48x the output volume at the default
        // caps, under the interpreter mutex). Now it is one memmove per
        // tail_cap bytes appended.
        if (tail_dropped_ >= tail_cap_) {
            tail_.erase(0, tail_dropped_);
            tail_dropped_ = 0;
        }
    }

    std::uint64_t total() const { return total_; }

    // Un-appends the last `n` bytes of the logical stream and returns the
    // ones still retained (bytes that already fell into the dropped gap come
    // back as nothing). For correcting attribution: bytes read before the
    // reader learned where one request's stream ended belong to the next.
    std::string TakeBack(std::uint64_t n) {
        n = std::min(n, total_);
        const auto tail = Tail();
        const auto from_tail = std::min<std::uint64_t>(n, tail.size());
        std::string taken(tail.substr(tail.size() - static_cast<std::size_t>(from_tail)));
        // Cuts only retained bytes, never into the dropped prefix.
        tail_.resize(tail_.size() - static_cast<std::size_t>(from_tail));
        total_ -= from_tail;
        auto rest = n - from_tail;
        if (rest > 0) {
            // The tail is exhausted; what remains is the gap, then the head.
            const auto from_gap = std::min<std::uint64_t>(rest, total_ - head_.size());
            total_ -= from_gap;
            rest -= from_gap;
            const auto from_head = std::min<std::uint64_t>(rest, head_.size());
            taken.insert(0, head_.substr(head_.size() - static_cast<std::size_t>(from_head)));
            head_.resize(head_.size() - static_cast<std::size_t>(from_head));
            total_ -= from_head;
        }
        return taken;
    }

    struct ReadResult {
        std::string text;         // retained slices, gap markers inline
        std::uint64_t total = 0;  // bytes ever appended (clamping reference)
        std::uint64_t next = 0;   // where the next Read should continue
        std::uint64_t lost = 0;   // bytes inside [offset, offset+len) not retained
        // Where retained bytes resume after each gap marker: (position in
        // `text`, stream offset). Marker bytes are not stream bytes, so a
        // text position past a marker is offset from its resume point, not
        // from the read's start.
        std::vector<std::pair<std::size_t, std::uint64_t>> resumes;
        // [begin, end) of each gap marker in `text`, its leading newline
        // included: lines starting inside one are synthetic, not stream
        // bytes, so python_output's grep never reports them as matches.
        std::vector<std::pair<std::size_t, std::size_t>> markers;

        bool InMarker(std::size_t text_pos) const {
            for (const auto& [begin, end] : markers) {
                if (text_pos >= begin && text_pos < end) return true;
            }
            return false;
        }

        // The stream offset of `text[text_pos]` for a read that started at
        // `read_offset` (what python_output's grep reports as a read: offset).
        std::uint64_t StreamOffsetAt(std::uint64_t read_offset, std::size_t text_pos) const {
            std::size_t base_text = 0;
            std::uint64_t base_stream = read_offset;
            for (const auto& [at, stream] : resumes) {
                if (at > text_pos) break;
                base_text = at;
                base_stream = stream;
            }
            return base_stream + (text_pos - base_text);
        }
    };

    // Reads [offset, offset + length) of the LOGICAL stream. Offsets are
    // absolute from the first byte ever appended; ranges that fell out of the
    // ring come back as an inline marker, counted in `lost`.
    ReadResult Read(std::uint64_t offset, std::size_t length) const {
        ReadResult out;
        out.total = total_;
        if (total_ == 0 || offset >= total_) {
            out.next = total_;
            return out;
        }
        // Clamped before the add: a model-supplied length near 2^64 wrapped
        // `offset + length` below `offset`, giving an empty slice whose
        // `next` pointed backwards.
        const auto end = offset + std::min<std::uint64_t>(length, total_ - offset);

        // The retained intervals of the logical stream. Head first; the tail
        // either continues it contiguously (while the stream is short enough
        // that the windows overlap) or starts after a real gap. Each interval
        // sits entirely inside ONE buffer, so Piece never straddles.
        Interval intervals[2];
        std::size_t n = 0;
        if (!head_.empty()) intervals[n++] = {0, head_.size()};
        const auto tail = Tail();
        if (!tail.empty() && total_ > head_.size()) {
            const auto tail_begin = total_ - tail.size();
            intervals[n++] = {tail_begin < head_.size() ? head_.size() : tail_begin, total_};
        }

        std::uint64_t cursor = offset;
        for (std::size_t i = 0; i < n && cursor < end; ++i) {
            const auto begin = std::max(intervals[i].begin, offset);
            const auto stop = std::min(intervals[i].end, end);
            if (stop <= begin) continue;  // interval outside the request
            if (begin > cursor) {
                const auto hole = begin - cursor;
                out.lost += hole;
                const auto marker_begin = out.text.size();
                out.text += "\n[..., " + std::to_string(hole) + " bytes lost ...]\n";
                out.markers.emplace_back(marker_begin, out.text.size());
                out.resumes.emplace_back(out.text.size(), begin);
            }
            out.text += Piece(begin, stop);
            cursor = stop;
        }
        if (cursor < end) {
            // The request ends inside dropped territory (past the tail
            // window's start, or past the head when the tail has not arrived).
            const auto hole = end - cursor;
            out.lost += hole;
            const auto marker_begin = out.text.size();
            out.text += "\n[..., " + std::to_string(hole) + " bytes lost ...]\n";
            out.markers.emplace_back(marker_begin, out.text.size());
            cursor = end;
        }
        out.next = end;
        return out;
    }

private:
    // [begin, end) inside ONE retained buffer: either entirely in the head or
    // entirely in the tail (Read's interval walk guarantees the split).
    std::string_view Piece(std::uint64_t begin, std::uint64_t end) const {
        if (begin < head_.size()) {
            return std::string_view(head_).substr(static_cast<std::size_t>(begin),
                                                  static_cast<std::size_t>(end - begin));
        }
        const auto tail = Tail();
        const auto tail_begin = total_ - tail.size();
        return tail.substr(static_cast<std::size_t>(begin - tail_begin),
                           static_cast<std::size_t>(end - begin));
    }

    // The retained tail window: tail_ minus its not-yet-compacted dropped
    // prefix.
    std::string_view Tail() const { return std::string_view(tail_).substr(tail_dropped_); }

    struct Interval {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };

    std::size_t head_cap_;
    std::size_t tail_cap_;
    std::string head_;       // first head_cap bytes, frozen when full
    std::string tail_;       // last tail_cap bytes after a dropped prefix
    std::size_t tail_dropped_ = 0;  // tail_'s dropped prefix, < tail_cap
    std::uint64_t total_ = 0;
};

}  // namespace minimal::tools_python
