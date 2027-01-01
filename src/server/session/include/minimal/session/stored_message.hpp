#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "minimal/llm/message.hpp"

namespace minimal::session {

// Who a message is from. agent_preset and model: what produced an ASSISTANT
// row (the loop's effective preset at append time -- a per-turn override
// included); user and tool-result rows carry none. sent_by: the session whose
// model wrote a USER row -- a child's task, from its launcher, at the start
// and at each continue. Empty = unknown (pre-v9 / pre-v18 rows), and for
// sent_by also "typed at this session".
struct MessageAttribution {
    std::string agent_preset{};
    std::string model{};    // "<provider>/<model>"
    std::string sent_by{};  // a session id
};

// One row of the messages table, decoded. Mirrors proto StoredMessage: the
// scrollback RPC is a thin translation of this type.
struct StoredMessage {
    std::int64_t seq = 0;
    llm::Message message;
    int token_count = 0;
    std::int64_t created_at_unix_ms = 0;
    MessageAttribution attribution;
};

// What a compaction reports alongside its checkpoint, for the scrollback row
// a client renders. tokens_before/after are whole-context sizes, both the
// loop's token counter's figure (one basis, so before/after compare; 0 =
// unknown);
// reported_tokens_before is the backend's count of the last request's context
// before the fold (0 = none reported).
struct CompactionMeta {
    std::int64_t folded_messages = 0;
    std::int64_t tokens_before = 0;
    std::int64_t tokens_after = 0;
    std::string trigger{};  // "auto" | "manual"
    // A guard's message (see AgentLoop::MaybeCompact). skipped = nothing was
    // folded: the record is a notice only, never a checkpoint.
    std::string warning{};
    bool skipped = false;
    std::int64_t reported_tokens_before = 0;
};

// What the store stamped on a new compaction record. The live event carries
// these same values: (at_seq, created_at_unix_ms) is the key a client merges a
// live event with the paged record by, so the two must agree exactly.
struct CompactionStamp {
    std::int64_t at_seq = -1;
    std::int64_t created_at_unix_ms = 0;
};

// One compaction, as scrollback shows it. at_seq is the last ACTIVE message
// seq when it ran -- the row renders right after that message; boundary_seq
// is the last seq its summary replaced.
struct CompactionRecord {
    std::int64_t boundary_seq = 0;
    std::int64_t at_seq = 0;
    llm::Message summary;
    CompactionMeta meta;
    std::int64_t created_at_unix_ms = 0;
};

// One keyset page. From GetMessagesPage: messages descending by seq, has_more
// true when an OLDER row exists past the page. From GetMessagesPageAfter (the
// delta fetch): ascending, has_more true when more NEWER rows remain. Either
// way the query fetches limit+1 and discards the probe row. compactions are
// the records a client interleaves with these rows without a second call
// (ascending by at_seq): those inside the page's seq range -- on the delta
// fetch, from the cursor through the page's last row.
struct MessagePage {
    std::vector<StoredMessage> messages;
    bool has_more = false;
    std::vector<CompactionRecord> compactions;
};

}  // namespace minimal::session
