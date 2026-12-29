#include "minimal/net/sse_parser.hpp"

#include <algorithm>
#include <stdexcept>

#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/net/policy.hpp"

namespace minimal::net {
namespace {

std::string_view strip_cr(std::string_view line) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

// A stream with no newline -- or a `data:` firehose that never sends the blank
// line that completes a frame -- grew line_buffer_ / pending_data_ without
// bound. Past kMaxSsePendingBytes the stream is broken, and the failure is
// thrown so the provider's existing catch-and-classify machinery turns it into
// an LlmError rather than letting a wedged proxy consume memory until the idle
// timeout.

}  // namespace

std::vector<SseFrame> SseParser::Feed(std::string_view chunk) {
    // The spec strips one leading UTF-8 BOM from the stream. Without this, the
    // first data line's field name became "\xEF\xBB\xBFdata" -- unknown field,
    // silently ignored -- and the first OpenAI chunk (id/model/role) was
    // dropped from every BOM-prefixed stream. The latch does NOT burn on a
    // short first chunk: a 1-2 byte write (a dribbling server, a split prologue)
    // used to set bom_checked_ with an insufficient prefix, and the split BOM
    // then survived into the first field name. Bytes are latched until a BOM's worth
    // are available, then fed through the normal path (one recursion level
    // deep -- bom_checked_ is set, so this branch is not re-entered).
    if (!bom_checked_) {
        bom_prefix_.append(chunk);
        if (bom_prefix_.size() < common::kUtf8Bom.size()) return {};
        bom_checked_ = true;
        if (std::string_view(bom_prefix_).starts_with(common::kUtf8Bom)) {
            bom_prefix_.erase(0, common::kUtf8Bom.size());
        }
        const std::string latched = std::move(bom_prefix_);
        return Feed(latched);
    }
    line_buffer_.append(chunk);

    std::vector<SseFrame> frames;
    std::size_t start = 0;
    // The held partial line was scanned already up to scanned_: a long line
    // dripping in small chunks is searched once, not from offset 0 on every
    // chunk (quadratic in the line's length).
    std::size_t scan_from = std::min(scanned_, line_buffer_.size());
    scanned_ = 0;
    while (true) {
        // The spec allows LF, CRLF, and a lone CR as line terminators. Only
        // '\n' was recognized: a CR-terminated stream never framed at all and
        // died at the 1 MiB cap. A '\r' that is the LAST byte held is not a
        // terminator yet -- it may be the first half of a CRLF split across
        // chunks, and terminating there would let the next chunk's '\n' flush
        // a partial frame as if it were complete.
        //
        // ONE scan for whichever terminator comes first. Two separate finds
        // made the '\r' search run to the END of the buffer for every line of
        // an LF-only stream (the common case): O(lines x chunk) per chunk.
        const std::size_t eol = line_buffer_.find_first_of("\r\n", std::max(start, scan_from));
        if (eol == std::string::npos) {
            scanned_ = line_buffer_.size() - start;
            break;
        }
        std::size_t advance = 1;
        if (line_buffer_[eol] == '\r') {
            if (eol + 1 == line_buffer_.size()) {
                scanned_ = eol - start;  // the '\r' is looked at again
                break;                   // wait for the byte after '\r'
            }
            if (line_buffer_[eol + 1] == '\n') advance = 2;
        }
        const std::string_view line =
            strip_cr(std::string_view(line_buffer_).substr(start, eol - start));
        start = eol + advance;

        if (line.empty()) {
            if (pending_has_data_) {
                SseFrame frame;
                frame.event = pending_event_;
                // Spec: the last-event-id buffer PERSISTS across dispatches --
                // it changes only when an event carries its own `id` field.
                // Clearing here deviated: an event stream that sets the id
                // once and then omits it lost the id on every later frame.
                frame.id = pending_id_;
                frame.data = pending_data_;
                if (!frame.data.empty() && frame.data.back() == '\n') frame.data.pop_back();
                frames.push_back(std::move(frame));
            }
            pending_event_ = "message";
            pending_data_.clear();
            pending_has_data_ = false;
            continue;
        }
        if (line.front() == ':') continue;  // comment line, ignored

        const std::size_t colon = line.find(':');
        std::string_view field, value;
        if (colon == std::string_view::npos) {
            field = line;
        } else {
            field = line.substr(0, colon);
            value = line.substr(colon + 1);
            if (!value.empty() && value.front() == ' ') value.remove_prefix(1);
        }

        if (field == "event") {
            // An empty event value is the spec's "message", not a name.
            pending_event_.assign(value.empty() ? "message" : value);
        } else if (field == "data") {
            if (pending_data_.size() + value.size() > kMaxSsePendingBytes) {
                throw std::runtime_error(
                    "SSE frame exceeded 1 MiB of data without a completing blank line");
            }
            pending_data_.append(value);
            pending_data_.push_back('\n');
            pending_has_data_ = true;
        } else if (field == "id") {
            // Spec: an id field containing U+0000 is ignored (it cannot be
            // transmitted in Last-Event-ID headers anyway); any other value
            // replaces the last-event-id buffer.
            if (value.find('\0') == std::string_view::npos) pending_id_.assign(value);
        }
        // Unknown fields (e.g. "retry") are ignored per the SSE spec.
    }
    line_buffer_.erase(0, start);
    // The cap bounds the UNTERMINATED line: after consuming every complete
    // line above, whatever remains in line_buffer_ has no terminator yet.
    // (The old pre-append check measured buffered TOTALS, so one chunk
    // carrying many complete lines tripped the "1 MiB line" error on
    // legitimate traffic.)
    if (line_buffer_.size() > kMaxSsePendingBytes) {
        throw std::runtime_error("SSE line exceeded 1 MiB without a newline");
    }
    return frames;
}

}  // namespace minimal::net
