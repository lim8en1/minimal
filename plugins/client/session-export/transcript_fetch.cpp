#include "transcript_fetch.hpp"

#include <algorithm>
#include <cstddef>
#include <tuple>
#include <utility>

#include "policy.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::session_export {

std::optional<Transcript> FetchTranscript(client::plugins::ClientApi& api,
                                          const std::string& session_id,
                                          std::optional<int> last) {
    Transcript transcript;
    if (last && *last < 1) {
        transcript.earlier_omitted = true;
        return transcript;
    }
    // Wide enough that a count near INT_MAX cannot wrap.
    const auto wanted = last ? static_cast<std::size_t>(*last) : std::size_t{0};
    std::optional<std::int64_t> before;
    for (;;) {
        const std::size_t remaining =
            last ? wanted - transcript.messages.size() : static_cast<std::size_t>(kPageSize);
        const int limit =
            static_cast<int>(std::min(remaining, static_cast<std::size_t>(kPageSize)));
        auto page = api.GetMessages(session_id, before, limit);
        if (!page) return std::nullopt;
        if (page->pruned) {
            // Not an empty session: one whose messages are gone.
            Transcript purged;
            purged.pruned = true;
            return purged;
        }
        // Pages come newest first; collected descending, reversed once below.
        for (auto& stored : page->messages) transcript.messages.push_back(std::move(stored));
        for (auto& compaction : page->compactions) {
            transcript.compactions.push_back(std::move(compaction));
        }
        // An empty page cannot advance the cursor: stop rather than loop --
        // and one that says more follows was not read whole.
        if (page->messages.empty()) {
            if (page->has_more) return std::nullopt;
            break;
        }
        if (!page->has_more) break;
        if (last && transcript.messages.size() >= wanted) {
            transcript.earlier_omitted = true;
            break;
        }
        before = transcript.messages.back().seq();
    }
    std::reverse(transcript.messages.begin(), transcript.messages.end());
    auto& compactions = transcript.compactions;
    std::sort(compactions.begin(), compactions.end(), [](const auto& a, const auto& b) {
        return std::tuple(a.at_seq(), a.created_at_unix_ms()) <
               std::tuple(b.at_seq(), b.created_at_unix_ms());
    });
    return transcript;
}

}  // namespace minimal::session_export
