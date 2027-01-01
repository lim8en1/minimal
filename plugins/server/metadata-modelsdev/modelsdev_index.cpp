#include "modelsdev_index.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_policy.hpp"
#include "policy.hpp"

namespace minimal::metadata_modelsdev {
namespace {

using nlohmann::json;

// The stored form's layout. A stored copy of another layout is not read: the
// next download replaces it.
constexpr int kStoredFormat = 1;  // NOLINT(readability-magic-numbers): the layout's own version

// A positive integer member of `node` within T's range, or nullopt: a
// non-positive or fractional limit is a data error, and a guessed window is
// worse than none.
template <typename T>
std::optional<T> PositiveMember(const json& node, const char* key) {
    if (!node.is_object()) return std::nullopt;
    const auto it = node.find(key);
    if (it == node.end()) return std::nullopt;
    if (it->is_number_unsigned()) {
        const auto value = it->get<std::uint64_t>();
        if (value == 0 || value > static_cast<std::uint64_t>(std::numeric_limits<T>::max())) {
            return std::nullopt;
        }
        return static_cast<T>(value);
    }
    if (!it->is_number_integer()) return std::nullopt;
    const auto value = it->get<std::int64_t>();
    if (value <= 0 || value > static_cast<std::int64_t>(std::numeric_limits<T>::max())) {
        return std::nullopt;
    }
    return static_cast<T>(value);
}

std::string StringMember(const json& node, const char* key) {
    if (!node.is_object()) return {};
    const auto it = node.find(key);
    if (it == node.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

// `words` that are non-empty strings, in order, once each.
std::vector<std::string> DistinctWords(const json& words) {
    std::vector<std::string> out;
    if (!words.is_array()) return out;
    for (const auto& value : words) {
        if (!value.is_string()) continue;
        std::string word = value.get<std::string>();
        if (word.empty() || std::find(out.begin(), out.end(), word) != out.end()) continue;
        out.push_back(std::move(word));
    }
    return out;
}

// The effort words of a record's reasoning_options, in order, once each.
// Only {"type": "effort"} entries are a ladder: "toggle" is reasoning on/off
// and "budget_tokens" a token count, neither a rung a selector names.
std::vector<std::string> EffortsOf(const json& record) {
    std::vector<std::string> out;
    const auto options = record.find("reasoning_options");
    if (options == record.end() || !options->is_array()) return out;
    for (const auto& option : *options) {
        if (!option.is_object() || StringMember(option, "type") != "effort") continue;
        const auto values = option.find("values");
        if (values == option.end()) continue;
        for (auto& word : DistinctWords(*values)) {
            if (std::find(out.begin(), out.end(), word) == out.end()) out.push_back(std::move(word));
        }
    }
    return out;
}

bool SaysAnything(const ModelFacts& facts) {
    return facts.context_window_tokens || facts.max_tokens || !facts.efforts.empty();
}

llm::MetadataAnswer AnswerOf(const ModelFacts& facts) {
    return llm::MetadataAnswer{facts.context_window_tokens, facts.max_tokens, facts.efforts};
}

// A base URL as host and path: scheme, user info, a default port, query,
// fragment and trailing slashes dropped, the host lowercased.
struct UrlParts {
    std::string host;
    std::string path;
};

UrlParts SplitUrl(std::string_view url) {
    std::string scheme;
    if (const auto end = url.find("://"); end != std::string_view::npos) {
        scheme = std::string(url.substr(0, end));
        std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        url.remove_prefix(end + 3);
    }
    if (const auto end = url.find_first_of("?#"); end != std::string_view::npos) {
        url = url.substr(0, end);
    }
    while (!url.empty() && url.back() == '/') url.remove_suffix(1);
    UrlParts parts;
    const auto slash = url.find('/');
    std::string_view authority = url.substr(0, slash);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
        authority.remove_prefix(at + 1);
    }
    // Only the url's own scheme's default: https://host:80 is another
    // origin than https://host. No scheme, either default.
    if ((scheme.empty() || scheme == "https") && authority.ends_with(":443")) {
        authority.remove_suffix(std::string_view(":443").size());
    } else if ((scheme.empty() || scheme == "http") && authority.ends_with(":80")) {
        authority.remove_suffix(std::string_view(":80").size());
    }
    parts.host = std::string(authority);
    std::transform(parts.host.begin(), parts.host.end(), parts.host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (slash != std::string_view::npos) parts.path = std::string(url.substr(slash));
    return parts;
}

struct Candidate {
    const std::string* table;
    const std::string* id;
    const ModelFacts* facts;
};

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// `table`'s ids matching `model_id`: the exact one, else (Substring only)
// every id containing it or contained in it.
std::vector<Candidate> MatchIn(const std::string& name, const ProviderTable& table,
                               const std::string& model_id, llm::MetadataMatch match) {
    if (const auto exact = table.models.find(model_id); exact != table.models.end()) {
        return {Candidate{&name, &exact->first, &exact->second}};
    }
    std::vector<Candidate> out;
    if (match != llm::MetadataMatch::Substring) return out;
    for (const auto& [id, facts] : table.models) {
        if (Contains(id, model_id) || Contains(model_id, id)) out.push_back({&name, &id, &facts});
    }
    return out;
}

bool IsExact(const Candidate& candidate, const std::string& model_id) {
    return *candidate.id == model_id;
}

std::string NameOf(const Candidate& candidate) { return *candidate.table + "/" + *candidate.id; }

// A remote table or model id fit for a log line: control characters (C0,
// DEL and C1) as '?', ill-formed UTF-8 as U+FFFD, and at most
// kMaxNotedNameBytes, cut on a character boundary -- the document is
// models.dev's, and a log line is the operator's.
std::string ForNote(std::string_view name) {
    std::string out;
    std::size_t i = 0;
    while (i < name.size()) {
        const char32_t cp = common::Utf8Decode(name, i);
        // NOLINTNEXTLINE(readability-magic-numbers) -- C0, DEL and C1 controls
        const bool control = cp < 0x20 || (cp >= 0x7f && cp <= 0x9f);
        // A code point AppendUtf8 refuses (a surrogate) appends nothing, so
        // the size bound below never came for a name of them: U+FFFD instead.
        if (!common::AppendUtf8(out, control ? U'?' : cp)) out.append(common::kUtf8Replacement);
        if (out.size() > kMaxNotedNameBytes) break;
    }
    return common::TruncateUtf8Bytes(out, kMaxNotedNameBytes);
}

// "a, b, c and 4 more" -- a note names a few, never hundreds.
std::string NameList(const std::vector<std::string>& names) {
    std::string out;
    const std::size_t shown = std::min(names.size(), kMaxNotedCandidates);
    for (std::size_t i = 0; i < shown; ++i) out += (i == 0 ? "" : ", ") + ForNote(names[i]);
    if (names.size() > shown) out += " and " + std::to_string(names.size() - shown) + " more";
    return out;
}

// What could settle it: a pin, when there is none, and exact matching, when
// the containment matches are the ambiguous ones.
std::string AmbiguousNote(const llm::MetadataQuery& query, llm::MetadataMatch match,
                          const std::vector<std::string>& names) {
    std::vector<std::string> remedies;
    if (query.metadata_provider.empty()) {
        remedies.push_back("set the entry's metadata_provider to the models.dev provider to read");
    }
    if (match == llm::MetadataMatch::Substring) remedies.push_back("set metadata_match to \"full\"");
    std::string note = "'" + ForNote(query.model_id) + "' of provider '" +
                       ForNote(query.provider_name) +
                       "' matches several different models.dev models (" + NameList(names) +
                       "); no metadata for it";
    for (std::size_t i = 0; i < remedies.size(); ++i) {
        note += (i == 0 ? ". To choose, " : ", or ") + remedies[i];
    }
    return note;
}

// One models.dev table, translated: see FromModelsDev.
ProviderTable TableFromModelsDev(const json& table) {
    ProviderTable out;
    out.api = StringMember(table, "api");
    const auto models = table.find("models");
    if (models == table.end() || !models->is_object()) return out;
    for (const auto& [key, record] : models->items()) {
        if (!record.is_object()) continue;
        // The record's own id is the wire id; the key is the same string in
        // practice, and the fallback when the id is missing.
        std::string id = StringMember(record, "id");
        if (id.empty()) id = key;
        if (id.empty()) continue;
        ModelFacts facts;
        if (const auto limit = record.find("limit"); limit != record.end()) {
            facts.context_window_tokens = PositiveMember<std::int64_t>(*limit, "context");
            facts.max_tokens = PositiveMember<int>(*limit, "output");
        }
        facts.efforts = EffortsOf(record);
        if (!SaysAnything(facts)) continue;
        const std::string canonical = StringMember(record, "canonical_model_id");
        if (canonical.find('/') != std::string::npos) facts.canonical = canonical;
        out.models.insert_or_assign(std::move(id), std::move(facts));
    }
    return out;
}

// What TableFromModelsDev reads, by the depth of a key in the document.
enum KeyDepth : int {
    kTableName = 1,
    kTableMember,   // "api", "models"
    kModelId,
    kRecordMember,  // "id", "limit", "reasoning_options", "canonical_model_id"
    kLimitMember,   // "context", "output"
    kOptionMember,  // a reasoning option's "type", "values"
};

bool Read(const std::vector<std::string>& keys) {
    const std::string& key = keys.back();
    switch (keys.size()) {
        case kTableName:
        case kModelId: return true;
        case kTableMember: return key == "api" || key == "models";
        case kRecordMember:
            return key == "id" || key == "limit" || key == "reasoning_options" ||
                   key == "canonical_model_id";
        case kLimitMember:
            return keys[kRecordMember - 1] == "limit" && (key == "context" || key == "output");
        case kOptionMember:
            return keys[kRecordMember - 1] == "reasoning_options" &&
                   (key == "type" || key == "values");
        default: return false;
    }
}

// api.json parsed table by table, as a json::parse callback: a member no
// translation reads is dropped as it is parsed, and each table is translated
// once complete and then dropped too, so no more than one table's reduced
// DOM is ever held -- the whole document's is several times its text. (A
// root member of another shape is no table, and is kept as a DOM keeps it.)
// A table named twice is the second, as in a DOM. Nesting past
// kMaxJsonDepth is refused as it opens: a document read as it arrives has
// no text to measure first.
class ModelsDevReader {
public:
    bool operator()(int depth, json::parse_event_t event, json& parsed) {
        if ((event == json::parse_event_t::object_start ||
             event == json::parse_event_t::array_start) &&
            depth >= static_cast<int>(llm::kMaxJsonDepth)) {
            throw std::runtime_error("nested too deeply");
        }
        if (event == json::parse_event_t::object_start && depth == 0) root_object_ = true;
        if (event == json::parse_event_t::key) {
            keys_.resize(static_cast<std::size_t>(depth));
            keys_.back() = parsed.get<std::string>();
            if (depth == kTableName) tables_.erase(keys_.back());
            return Read(keys_);
        }
        if (event == json::parse_event_t::object_end && depth == kTableName) {
            if (root_object_) tables_.insert_or_assign(keys_.front(), TableFromModelsDev(parsed));
            return false;
        }
        return true;
    }

    std::map<std::string, ProviderTable> Take() { return std::move(tables_); }

private:
    bool root_object_ = false;
    std::vector<std::string> keys_;  // keys_[d - 1]: the key at depth d
    std::map<std::string, ProviderTable> tables_;
};

constexpr const char* kNotStored = "not a stored catalog of this version";

// A stored copy's members above its tables: this version's format, and a
// tables object.
bool IsStoredHeader(const json& stored) {
    if (!stored.is_object()) return false;
    const auto format = stored.find("format");
    const auto tables = stored.find("tables");
    return format != stored.end() && format->is_number_integer() &&
           format->get<std::int64_t>() == kStoredFormat && tables != stored.end() &&
           tables->is_object();
}

json TableToStored(const ProviderTable& table) {
    json models = json::object();
    for (const auto& [id, facts] : table.models) {
        json record = json::object();
        if (facts.context_window_tokens) record["context"] = *facts.context_window_tokens;
        if (facts.max_tokens) record["output"] = *facts.max_tokens;
        if (!facts.efforts.empty()) record["efforts"] = facts.efforts;
        if (!facts.canonical.empty()) record["canonical"] = facts.canonical;
        models[id] = std::move(record);
    }
    return json{{"api", table.api}, {"models", std::move(models)}};
}

// One stored table, read back. Throws on one of the wrong shape.
ProviderTable TableFromStored(const std::string& name, const json& table) {
    // The name is the document's, and the message reaches the log.
    if (!table.is_object()) {
        throw std::runtime_error("table '" + ForNote(name) + "' is not an object");
    }
    ProviderTable out;
    out.api = StringMember(table, "api");
    const auto models = table.find("models");
    if (models == table.end() || !models->is_object()) {
        throw std::runtime_error("table '" + ForNote(name) + "' has no models object");
    }
    // Read back under the download's rules: a record past them (a store
    // written by hand, or damaged) is dropped like a malformed download's.
    for (const auto& [id, record] : models->items()) {
        if (id.empty() || !record.is_object()) continue;
        ModelFacts facts;
        facts.context_window_tokens = PositiveMember<std::int64_t>(record, "context");
        facts.max_tokens = PositiveMember<int>(record, "output");
        if (const auto efforts = record.find("efforts"); efforts != record.end()) {
            facts.efforts = DistinctWords(*efforts);
        }
        if (!SaysAnything(facts)) continue;
        const std::string canonical = StringMember(record, "canonical");
        if (canonical.find('/') != std::string::npos) facts.canonical = canonical;
        out.models.emplace(id, std::move(facts));
    }
    return out;
}

// A stored copy parsed table by table, as a json::parse callback: each table
// is read back once complete and then dropped, the header kept. A damaged
// table's error waits for the end, where FromStored's order applies: the
// header first, then the first damaged table by name -- a table that is no
// object is the one left behind in the header's tables.
class StoredReader {
public:
    bool operator()(int depth, json::parse_event_t event, json& parsed) {
        switch (event) {
            case json::parse_event_t::object_start:
            case json::parse_event_t::array_start:
                if (depth == 0) root_object_ = event == json::parse_event_t::object_start;
                if (depth == 1) {
                    in_tables_ = root_object_ && key_ == "tables" &&
                                 event == json::parse_event_t::object_start;
                }
                return true;
            case json::parse_event_t::key:
                if (depth == 1) {
                    key_ = parsed.get<std::string>();
                    in_tables_ = false;
                    // A repeated tables member is the second, as in a DOM.
                    if (key_ == "tables") {
                        tables_.clear();
                        errors_.clear();
                    }
                } else if (depth == 2 && in_tables_) {
                    name_ = parsed.get<std::string>();
                    tables_.erase(name_);
                    errors_.erase(name_);
                }
                return true;
            case json::parse_event_t::object_end:
                if (depth != 2 || !in_tables_) return true;
                try {
                    tables_.insert_or_assign(name_, TableFromStored(name_, parsed));
                } catch (const std::runtime_error& error) {
                    errors_.insert_or_assign(name_, error.what());
                }
                return false;
            default: return true;
        }
    }

    // The tables, or the first damaged one's error. `left`: what the parse
    // kept of the tables member -- the members that were no object.
    std::map<std::string, ProviderTable> Take(const json& left) {
        for (const auto& [name, table] : left.items()) {
            try {
                (void)TableFromStored(name, table);
            } catch (const std::runtime_error& error) {
                errors_.insert_or_assign(name, error.what());
            }
        }
        if (!errors_.empty()) throw std::runtime_error(errors_.begin()->second);
        return std::move(tables_);
    }

private:
    bool root_object_ = false;
    bool in_tables_ = false;  // inside the root's tables object
    std::string key_;         // the root member being parsed
    std::string name_;        // the table being parsed
    std::map<std::string, ProviderTable> tables_;
    std::map<std::string, std::string> errors_;
};

std::string Dump(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace

ModelsDevIndex ModelsDevIndex::FromModelsDev(const json& document) {
    ModelsDevIndex index;
    if (!document.is_object()) return index;
    for (const auto& [name, table] : document.items()) {
        if (table.is_object()) index.tables_.insert_or_assign(name, TableFromModelsDev(table));
    }
    return index;
}

template <typename... Text>
ModelsDevIndex ModelsDevIndex::Translate(Text... text) {
    ModelsDevReader reader;
    // What is left once the tables are taken out: nothing a translation reads.
    [[maybe_unused]] const json rest = json::parse(text..., std::ref(reader));
    ModelsDevIndex index;
    index.tables_ = reader.Take();
    return index;
}

ModelsDevIndex ModelsDevIndex::ParseModelsDev(std::string_view text) { return Translate(text); }

ModelsDevIndex ModelsDevIndex::ParseModelsDev(net::BodyPipe::Iterator first,
                                              net::BodyPipe::Iterator last) {
    return Translate(first, last);
}

std::string ModelsDevIndex::ToStored(const json& header) const {
    // The header's members, then the tables one at a time: the stored form
    // whole, as a DOM, is several times its text.
    json head = header;
    if (head.is_object()) head.erase("tables");
    head["format"] = kStoredFormat;
    std::string text = Dump(head);
    text.pop_back();  // the closing brace: the tables member follows
    text += ",\"tables\":{";
    bool first = true;
    for (const auto& [name, table] : tables_) {
        if (!first) text += ',';
        first = false;
        text += Dump(json(name));
        text += ':';
        text += Dump(TableToStored(table));
    }
    text += "}}";
    return text;
}

ModelsDevIndex ModelsDevIndex::FromStored(const json& stored) {
    if (!IsStoredHeader(stored)) throw std::runtime_error(kNotStored);
    ModelsDevIndex index;
    // In name order, the first damaged table refusing the whole copy.
    for (const auto& [name, table] : stored.at("tables").items()) {
        index.tables_.emplace(name, TableFromStored(name, table));
    }
    return index;
}

ModelsDevIndex ModelsDevIndex::ParseStored(std::string_view text, json& header) {
    StoredReader reader;
    header = json::parse(text, std::ref(reader));
    if (!IsStoredHeader(header)) throw std::runtime_error(kNotStored);
    ModelsDevIndex index;
    index.tables_ = reader.Take(header.at("tables"));
    header.erase("tables");
    return index;
}

std::size_t ModelsDevIndex::ModelCount() const {
    std::size_t count = 0;
    for (const auto& [name, table] : tables_) count += table.models.size();
    return count;
}

LookupResult ModelsDevIndex::Lookup(const llm::MetadataQuery& query,
                                    llm::MetadataMatch match) const {
    if (query.model_id.empty()) return {};

    // One table's answer: its single match, else a miss or an ambiguity.
    const auto from_table = [&](const std::string& name, const ProviderTable& table,
                                bool& ambiguous) -> LookupResult {
        const auto found = MatchIn(name, table, query.model_id, match);
        if (found.size() == 1) return {AnswerOf(*found.front().facts), {}};
        if (found.empty()) return {};
        ambiguous = true;
        std::vector<std::string> names;
        for (const auto& candidate : found) names.push_back(NameOf(candidate));
        return {std::nullopt, AmbiguousNote(query, match, names)};
    };

    // 1. The pin: that table, or nothing.
    if (!query.metadata_provider.empty()) {
        const auto pinned = tables_.find(query.metadata_provider);
        if (pinned == tables_.end()) {
            return {std::nullopt, "provider '" + ForNote(query.provider_name) +
                                      "' pins metadata_provider '" +
                                      ForNote(query.metadata_provider) +
                                      "', which models.dev does not have; no metadata for its "
                                      "models"};
        }
        bool ambiguous = false;
        return from_table(pinned->first, pinned->second, ambiguous);
    }

    // 2. The platform the entry's url names, when it lists the model.
    if (!query.base_url.empty()) {
        const UrlParts wanted = SplitUrl(query.base_url);
        std::vector<const std::pair<const std::string, ProviderTable>*> same_host;
        for (const auto& entry : tables_) {
            if (entry.second.api.empty()) continue;
            if (SplitUrl(entry.second.api).host == wanted.host) same_host.push_back(&entry);
        }
        if (same_host.size() > 1) {
            std::erase_if(same_host, [&](const auto* entry) {
                return SplitUrl(entry->second.api).path != wanted.path;
            });
        }
        if (same_host.size() == 1) {
            // Its own record, when it has exactly one; otherwise every table
            // decides (exact ids first, copies counted once).
            bool ambiguous = false;
            LookupResult own = from_table(same_host.front()->first, same_host.front()->second,
                                          ambiguous);
            if (own.answer) return own;
        }
    }

    // 3. Every table. With Substring, an exact id anywhere outranks every
    // containment match.
    std::vector<Candidate> candidates;
    for (const auto& [name, table] : tables_) {
        for (const auto& candidate : MatchIn(name, table, query.model_id, match)) {
            candidates.push_back(candidate);
        }
    }
    if (candidates.empty()) return {};
    if (std::any_of(candidates.begin(), candidates.end(),
                    [&](const Candidate& c) { return IsExact(c, query.model_id); })) {
        std::erase_if(candidates, [&](const Candidate& c) { return !IsExact(c, query.model_id); });
    }
    // Each candidate stands for the record it copies, when models.dev names
    // one it has; resold copies of one model then count once, with the
    // original's numbers.
    std::map<std::string, const ModelFacts*> distinct;
    std::vector<std::string> names;
    for (const auto& candidate : candidates) {
        std::string key = NameOf(candidate);
        const ModelFacts* facts = candidate.facts;
        if (const std::string& canonical = facts->canonical; !canonical.empty()) {
            const auto slash = canonical.find('/');
            const auto table = tables_.find(canonical.substr(0, slash));
            if (table != tables_.end()) {
                if (const auto original = table->second.models.find(canonical.substr(slash + 1));
                    original != table->second.models.end()) {
                    key = canonical;
                    facts = &original->second;
                }
            }
        }
        if (distinct.emplace(key, facts).second) names.push_back(std::move(key));
    }
    // Several originals that agree are one answer all the same.
    const ModelFacts& first = *distinct.begin()->second;
    const bool agree = std::all_of(distinct.begin(), distinct.end(), [&](const auto& entry) {
        return entry.second->context_window_tokens == first.context_window_tokens &&
               entry.second->max_tokens == first.max_tokens &&
               entry.second->efforts == first.efforts;
    });
    if (agree) return {AnswerOf(first), {}};
    return {std::nullopt, AmbiguousNote(query, match, names)};
}

}  // namespace minimal::metadata_modelsdev
