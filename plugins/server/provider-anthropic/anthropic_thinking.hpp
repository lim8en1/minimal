#pragma once

// A thinking block's Anthropic replay record, kept in the block's opaque
// llm::ThinkingBlock::provider_data: a JSON object of the wire block's own
// opaque fields, by their wire names --
//   {"signature": "..."}  a `thinking` block (signature_delta, concatenated)
//   {"data": "..."}       a `redacted_thinking` block (no text of its own)
// Core stores the string and never parses it -- it reads only whether there
// is one (a stream guard drops it with the text it signs) and its size (the
// compactor's token estimate); this plugin alone writes and reads what it
// says. Changing the shape means migrating stored sessions.

#include <optional>
#include <string>

#include "minimal/llm/message.hpp"

namespace minimal::provider_anthropic {

// A thinking block as the API sent it. Unsigned (`signature` nullopt or
// empty): no provider_data, and it can never be replayed.
llm::ThinkingBlock SignedThinking(std::string text, std::optional<std::string> signature);
// A redacted_thinking block: no text, its data blob for replay (none for an
// empty blob, which has nothing to replay).
llm::ThinkingBlock RedactedThinking(std::string data);

struct ThinkingRecord {
    std::optional<std::string> signature;
    std::optional<std::string> data;
};

// The record in `block`'s provider_data. Empty for a block with none, or
// with one this plugin did not write (not an object of string fields); an
// empty string field counts as absent.
ThinkingRecord ReadThinkingRecord(const llm::ThinkingBlock& block);

}  // namespace minimal::provider_anthropic
