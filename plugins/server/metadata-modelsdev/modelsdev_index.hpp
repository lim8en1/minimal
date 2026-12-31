#pragma once

// models.dev's catalog, reduced to what a metadata answer carries, and the
// lookup over it. Pure: no I/O, no clock, no locks -- one immutable instance
// is shared by every lookup until a refresh replaces it whole.
//
// models.dev (https://models.dev/api.json) is one table per hosting platform
// ("anthropic", "openai", "openrouter", "azure", ...), each a map of model id
// -> record. A record says, among much else:
//
//   limit.context              -> MetadataAnswer::context_window_tokens
//   limit.output               -> MetadataAnswer::max_tokens
//   reasoning_options          -> MetadataAnswer::efforts: the "values" of its
//                                 {"type": "effort"} entries, in order;
//                                 "toggle" and "budget_tokens" are no ladder
//   canonical_model_id         "<table>/<id>" of the record a resold model
//                              (azure's gpt-4o) is a copy of, used to tell
//                              one model listed by many platforms from
//                              several different models sharing an id
//   (table) api                the platform's base URL, matched against the
//                              entry's url to pick its table
//
// Which table answers a query:
//   1. the entry's `metadata_provider` pin, when set: that table only (an
//      unknown name answers nothing, with a note);
//   2. else the table whose `api` is the entry's url (same host; the same
//      path too when several tables share the host), when it has the model:
//      the platform's own numbers;
//   3. else every table: the candidates are reduced to the records they are
//      copies of (canonical_model_id), and answer when that leaves one
//      record, or several that agree. Otherwise the id is ambiguous (a
//      note): enrichment guesses nothing.
// Within a table, MetadataMatch::Full is id equality; Substring prefers an
// exact id and otherwise takes the one id that contains, or is contained in,
// the query's (several: ambiguous).

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/net/body_pipe.hpp"

namespace minimal::metadata_modelsdev {

// One record, reduced.
struct ModelFacts {
    std::optional<std::int64_t> context_window_tokens;
    std::optional<int> max_tokens;
    std::vector<std::string> efforts;
    std::string canonical;  // "<table>/<id>", or empty

    bool operator==(const ModelFacts&) const = default;
};

struct ProviderTable {
    std::string api;  // the platform's base URL; empty when models.dev has none
    std::map<std::string, ModelFacts> models;

    bool operator==(const ProviderTable&) const = default;
};

// Lookup's result: the answer, or why there is none when that is worth
// telling the operator (an unknown pin, an ambiguous id). A plain miss has
// neither.
struct LookupResult {
    std::optional<llm::MetadataAnswer> answer;
    std::string note;
};

class ModelsDevIndex {
public:
    // models.dev's api.json, translated. Tolerant: a record or table of the
    // wrong shape is skipped, a non-positive or fractional limit is absent,
    // and a record that says nothing usable is left out.
    static ModelsDevIndex FromModelsDev(const nlohmann::json& document);
    // The same from the document's text, translated as it is parsed: a
    // document of api.json's shape is never held whole as a DOM, several
    // times its text. Throws nlohmann::json::parse_error on text that is not
    // JSON, as json::parse, and std::runtime_error on text nested past
    // llm::kMaxJsonDepth.
    static ModelsDevIndex ParseModelsDev(std::string_view text);
    // The same from a download read as it arrives (BodyPipe), on the pipe's
    // reader thread: the text is not held whole either. Throws as the above.
    static ModelsDevIndex ParseModelsDev(net::BodyPipe::Iterator first, net::BodyPipe::Iterator last);

    // The plugin's stored form (ToStored), read back. Throws
    // std::runtime_error on a document that is not one.
    static ModelsDevIndex FromStored(const nlohmann::json& stored);
    // The same from the stored text, read back as it is parsed; `header` is
    // the document without its tables member (its format, and what ToStored
    // was given). Throws as FromStored, and nlohmann::json::parse_error on
    // text that is not JSON.
    static ModelsDevIndex ParseStored(std::string_view text, nlohmann::json& header);
    // The stored form's text: the object `header`'s members, and the
    // index's format and tables (a header member of either name is not
    // written).
    std::string ToStored(const nlohmann::json& header) const;

    std::size_t TableCount() const { return tables_.size(); }
    std::size_t ModelCount() const;

    LookupResult Lookup(const llm::MetadataQuery& query, llm::MetadataMatch match) const;

    bool operator==(const ModelsDevIndex&) const = default;

private:
    // ParseModelsDev over either kind of text: json::parse's arguments.
    template <typename... Text>
    static ModelsDevIndex Translate(Text... text);

    std::map<std::string, ProviderTable> tables_;
};

}  // namespace minimal::metadata_modelsdev
