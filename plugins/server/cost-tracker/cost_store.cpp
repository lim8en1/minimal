#include "cost_store.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"
#include "minimal/plugins/policy.hpp"
#include "policy.hpp"

namespace minimal::cost_tracker {
namespace {

constexpr const char* kParentKey = "parent_session_id";
constexpr const char* kProjectKey = "project_root";
constexpr const char* kTurnsKey = "turns";

constexpr const char* kModelKey = "model";
constexpr const char* kAtKey = "at";
constexpr const char* kInKey = "in";
constexpr const char* kOutKey = "out";
constexpr const char* kCacheReadKey = "cr";
constexpr const char* kCacheWriteKey = "cw";
constexpr const char* kReportedKey = "reported";
constexpr const char* kPartialKey = "partial";
constexpr const char* kFirstSeqKey = "fs";
constexpr const char* kLastSeqKey = "ls";
// The provider (PricedProvider), absent from records written before it was
// kept -- which are priced by model id alone.
constexpr const char* kProviderKey = "pv";
constexpr const char* kProviderNameKey = "name";
constexpr const char* kProviderHostKey = "host";
constexpr const char* kProviderPortKey = "port";
constexpr const char* kProviderListedKey = "listed";
constexpr std::int64_t kMaxPort = 65535;  // NOLINT(readability-magic-numbers): a 16-bit TCP port

nlohmann::json ParseOrThrow(std::string_view json, const std::string& session_id) {
    try {
        return nlohmann::json::parse(json);
    } catch (const std::exception& error) {
        throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                 " is not valid JSON: " + error.what());
    }
}

// The blob's session-level fields. Both TOLERANT of absence: blobs written
// before project_root existed decode with it empty (project_scope.hpp fills
// the gap from the session database).
SessionHistory DecodeHistory(const nlohmann::json& document, const std::string& session_id) {
    if (!document.is_object()) {
        throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                 " is not an object");
    }
    SessionHistory history;
    // Present but not a string is corruption, as for a turn's fields: a
    // default here would be rewritten over the stored link on the next save.
    const auto text = [&](const char* key, std::string& out) {
        const auto it = document.find(key);
        if (it == document.end()) return;
        if (!it->is_string()) {
            throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                     " has a malformed \"" + key + "\"");
        }
        out = it->get<std::string>();
    };
    text(kParentKey, history.parent_session_id);
    text(kProjectKey, history.project_root);
    return history;
}

nlohmann::json EncodeTurn(const TurnRecord& turn) {
    nlohmann::json entry{
        {kModelKey, turn.model},
        {kAtKey, turn.at_unix_ms},
        {kInKey, turn.usage.input_tokens},
        {kOutKey, turn.usage.output_tokens},
        {kCacheReadKey, turn.usage.cache_read_tokens},
        {kCacheWriteKey, turn.usage.cache_write_tokens},
        {kReportedKey, turn.usage.usage_reported},
        {kPartialKey, turn.usage.usage_partial},
        {kFirstSeqKey, turn.first_seq},
        {kLastSeqKey, turn.last_seq},
    };
    if (turn.provider.recorded()) {
        nlohmann::json provider{{kProviderNameKey, turn.provider.name},
                                {kProviderHostKey, turn.provider.host},
                                {kProviderPortKey, turn.provider.port}};
        if (turn.provider.listed) provider[kProviderListedKey] = RateToJson(*turn.provider.listed);
        entry[kProviderKey] = std::move(provider);
    }
    return entry;
}

// A field present with the wrong type is corruption, not an older blob:
// throws naming it (cost_store.hpp's contract), where a silent default would
// price the turn at $0 and the next AppendTurn would rewrite the blob over it.
// Absent fields stay tolerated -- older blobs lack the newer ones.
using IsType = bool (nlohmann::json::*)() const noexcept;
const nlohmann::json* Field(const nlohmann::json& entry, const char* key, IsType is,
                            const std::string& session_id) {
    const auto it = entry.find(key);
    if (it == entry.end()) return nullptr;
    if (!((*it).*is)()) {
        throw std::runtime_error("cost-tracker: stored turn for session " + session_id +
                                 " has a malformed \"" + key + "\"");
    }
    return &*it;
}

// A turn's "pv": written whole by EncodeTurn, so anything short of that --
// a field missing, of the wrong type, a port that is none, a listed price
// that is not one -- is corruption, never an older record (which has no "pv"
// at all): read leniently, it would price the turn by model id alone.
PricedProvider DecodeProvider(const nlohmann::json& provider, const std::string& session_id) {
    const auto malformed = [&](const char* key) {
        return std::runtime_error("cost-tracker: stored turn for session " + session_id +
                                  " has a malformed \"" + kProviderKey + "." + key + "\"");
    };
    const auto required = [&](const char* key, bool (nlohmann::json::*is)() const noexcept)
        -> const nlohmann::json& {
        const auto it = provider.find(key);
        if (it == provider.end() || !((*it).*is)()) throw malformed(key);
        return *it;
    };
    PricedProvider decoded;
    decoded.name = required(kProviderNameKey, &nlohmann::json::is_string).get<std::string>();
    decoded.host = required(kProviderHostKey, &nlohmann::json::is_string).get<std::string>();
    const auto& port = required(kProviderPortKey, &nlohmann::json::is_number_integer);
    // Unsigned past int64 included: compared as what it is, never wrapped.
    if (port.is_number_unsigned()
            ? port.get<std::uint64_t>() > static_cast<std::uint64_t>(kMaxPort)
            : (port.get<std::int64_t>() < 0 || port.get<std::int64_t>() > kMaxPort)) {
        throw malformed(kProviderPortKey);
    }
    decoded.port = port.get<int>();
    if (const auto listed = provider.find(kProviderListedKey); listed != provider.end()) {
        if (!listed->is_object()) throw malformed(kProviderListedKey);
        // RateToJson's shape: its four prices, each present and a
        // non-negative finite number (a missing one would price at $0), and
        // the platform it writes when it has one.
        for (const auto& [key, value] : listed->items()) {
            if (key == "platform") {
                if (!value.is_string()) throw malformed(kProviderListedKey);
                continue;
            }
            if (!value.is_number() || !(value.get<double>() >= 0.0) ||
                !std::isfinite(value.get<double>())) {
                throw malformed(kProviderListedKey);
            }
        }
        for (const char* price : {"input", "output", "cache_read", "cache_write"}) {
            if (!listed->contains(price)) throw malformed(kProviderListedKey);
        }
        decoded.listed = RateFromJson(*listed);
        if (!decoded.listed) throw malformed(kProviderListedKey);
    }
    return decoded;
}

TurnRecord DecodeTurn(const nlohmann::json& entry, const std::string& session_id) {
    if (!entry.is_object()) {
        throw std::runtime_error("cost-tracker: stored turn for session " + session_id +
                                 " is not an object");
    }
    using Json = nlohmann::json;
    // An integer an int64 holds: a positive one past it (stored unsigned)
    // is corruption like any other malformed field -- the runtime_error the
    // header promises, never a value wrapped negative.
    const auto integer = [&](const char* key) {
        const auto* field = Field(entry, key, &Json::is_number_integer, session_id);
        if (field != nullptr && field->is_number_unsigned() &&
            field->get<std::uint64_t>() >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw std::runtime_error("cost-tracker: stored turn for session " + session_id +
                                     " has a malformed \"" + key + "\"");
        }
        return field;
    };
    const auto boolean = [&](const char* key) {
        return Field(entry, key, &Json::is_boolean, session_id);
    };
    const auto tokens = [&](const char* key, std::int64_t& out) {
        if (const auto* field = integer(key)) {
            out = std::max<std::int64_t>(field->get<std::int64_t>(), 0);
        }
    };
    TurnRecord turn;
    if (const auto* field = Field(entry, kModelKey, &Json::is_string, session_id)) {
        turn.model = field->get<std::string>();
    }
    if (const auto* field = integer(kAtKey)) turn.at_unix_ms = field->get<std::int64_t>();
    tokens(kInKey, turn.usage.input_tokens);
    tokens(kOutKey, turn.usage.output_tokens);
    tokens(kCacheReadKey, turn.usage.cache_read_tokens);
    tokens(kCacheWriteKey, turn.usage.cache_write_tokens);
    if (const auto* field = boolean(kReportedKey)) turn.usage.usage_reported = field->get<bool>();
    // Absent in blobs written before lower bounds were priced: those turns
    // were recorded whole-or-unpriced, so "not partial" is what they meant.
    if (const auto* field = boolean(kPartialKey)) turn.usage.usage_partial = field->get<bool>();
    // TOLERANT of absence: blobs written before the seq bounds existed decode
    // with the struct's -1 sentinel. A record without bounds is never cut on
    // rewind -- it cannot be classified, and it predates the fix.
    if (const auto* field = integer(kFirstSeqKey)) turn.first_seq = field->get<std::int64_t>();
    if (const auto* field = integer(kLastSeqKey)) turn.last_seq = field->get<std::int64_t>();
    if (const auto* provider = Field(entry, kProviderKey, &Json::is_object, session_id)) {
        turn.provider = DecodeProvider(*provider, session_id);
    }
    return turn;
}

}  // namespace

namespace {

constexpr const char* kChunkGenKey = "chunk_gen";
constexpr const char* kChunksKey = "chunks";

// Replace, not throw, on invalid UTF-8: a project path is bytes, and a strict
// dump failed every write of a session in such a directory -- its whole cost
// history lost, its budget under-counted.
std::string Dump(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string HeadKey(const std::string& session_id) { return kSessionKeyPrefix + session_id; }

std::string ChunkKey(const std::string& session_id, std::int64_t gen, std::int64_t index) {
    return kHistoryChunkKeyPrefix + session_id + "/" + std::to_string(gen) + "/" +
           std::to_string(index);
}

// A session's head (cost_store.hpp "SHAPE"), read: the session fields, where
// its chunks are, and its tail as stored -- an append writes the tail back
// as it was, so it is decoded only to be checked.
struct Head {
    SessionHistory fields;  // parent and project; turns empty
    std::int64_t chunk_gen = 0;
    std::int64_t chunks = 0;
    nlohmann::json tail = nlohmann::json::array();
};

std::optional<Head> ReadHead(const plugins::PluginStorage& storage,
                             const std::string& session_id) {
    const auto stored = storage.Get(kStorageNamespace, HeadKey(session_id));
    if (!stored) return std::nullopt;
    nlohmann::json document = ParseOrThrow(*stored, session_id);
    Head head;
    head.fields = DecodeHistory(document, session_id);
    // Absent in a head from before chunks: it has none, and all its turns
    // are its tail.
    const auto count = [&](const char* key, std::int64_t& out) {
        const auto it = document.find(key);
        if (it == document.end()) return;
        const bool fits = it->is_number_unsigned()
                              ? it->get<std::uint64_t>() <= static_cast<std::uint64_t>(
                                                                std::numeric_limits<std::int64_t>::max())
                              : it->is_number_integer() && it->get<std::int64_t>() >= 0;
        if (!fits) {
            throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                     " has a malformed \"" + key + "\"");
        }
        out = it->get<std::int64_t>();
    };
    count(kChunkGenKey, head.chunk_gen);
    count(kChunksKey, head.chunks);
    if (const auto it = document.find(kTurnsKey); it != document.end()) {
        if (!it->is_array()) {
            throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                     " has a malformed \"turns\"");
        }
        head.tail = std::move(*it);
    }
    return head;
}

std::string DumpHead(const Head& head) {
    nlohmann::json document = nlohmann::json::object();
    document[kParentKey] = head.fields.parent_session_id;
    document[kProjectKey] = head.fields.project_root;
    document[kChunkGenKey] = head.chunk_gen;
    document[kChunksKey] = head.chunks;
    document[kTurnsKey] = head.tail;
    return Dump(document);
}

// `turns` cut, in order, into chunk values of about kHistoryChunkBytes each.
// A turn larger than that alone is a chunk of its own.
struct Chunk {
    std::size_t first_turn = 0;
    std::string value;  // a JSON array of turns
};
std::vector<Chunk> SplitIntoChunks(const nlohmann::json& turns) {
    std::vector<Chunk> chunks;
    for (std::size_t i = 0; i < turns.size(); ++i) {
        const std::string entry = Dump(turns[i]);
        // The comma and the closing bracket count too.
        if (chunks.empty() ||
            chunks.back().value.size() + entry.size() + 2 > kHistoryChunkBytes) {
            if (!chunks.empty()) chunks.back().value += ']';
            chunks.push_back(Chunk{i, "["});
        } else {
            chunks.back().value += ',';
        }
        chunks.back().value += entry;
    }
    if (!chunks.empty()) chunks.back().value += ']';
    return chunks;
}

void AppendChunk(const nlohmann::json& chunk, const std::string& session_id,
                 std::int64_t index, std::vector<TurnRecord>& turns) {
    if (!chunk.is_array()) {
        throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                 " has a malformed chunk " + std::to_string(index));
    }
    for (const auto& entry : chunk) turns.push_back(DecodeTurn(entry, session_id));
}

// One state per storage, shared by every CostStore over it: a cache keyed on
// one store's generation must see writes made through another, and a read
// through one must not see a history half replaced through another.
// Storages live for the process, so the map only grows by the handful there
// are.
std::shared_ptr<CostStore::Shared> SharedFor(const plugins::PluginStorage* storage) {
    static std::mutex mtx;
    static std::map<const plugins::PluginStorage*, std::shared_ptr<CostStore::Shared>> shared;
    std::lock_guard<std::mutex> lock(mtx);
    auto& slot = shared[storage];
    if (!slot) slot = std::make_shared<CostStore::Shared>();
    return slot;
}

}  // namespace

static_assert(kHistoryChunkBytes * 4 <= plugins::kMaxPluginStorageValueBytes,
              "a chunk, and a head with its tail, must stay far under the per-value cap");

CostStore::CostStore(plugins::PluginStorage* storage)
    : storage_(storage), shared_(SharedFor(storage)) {}

void CostStore::AppendTurn(const std::string& session_id, const std::string& parent_session_id,
                           const std::string& project_root, const TurnRecord& turn) {
    if (storage_ == nullptr) return;  // degraded: no storage seam, no history
    if (session_id.empty()) {
        // An empty id would store under the degenerate key "session:" --
        // visible to every enumeration and shared by every caller that
        // forgot its id. Same guard checklist_store applies.
        throw std::runtime_error("cost-tracker: no session to record the turn under");
    }
    const std::unique_lock<std::shared_mutex> lock(shared_->mu);
    std::optional<Head> stored = ReadHead(*storage_, session_id);
    Head head = stored ? std::move(*stored) : Head{};
    // A corrupt stored turn refuses the append, as Load refuses the read:
    // written back past it, the corruption would only be buried deeper.
    for (const auto& entry : head.tail) (void)DecodeTurn(entry, session_id);
    // The first recorded turn pins the parent and the project: both are
    // properties of the session, and SessionInfo repeats them identically on
    // every later OnTurnCompleted anyway. A head from before project_root
    // existed gains it on its next turn.
    if (head.fields.parent_session_id.empty() && !parent_session_id.empty()) {
        head.fields.parent_session_id = parent_session_id;
    }
    if (head.fields.project_root.empty() && !project_root.empty()) {
        head.fields.project_root = project_root;
    }
    head.tail.push_back(EncodeTurn(turn));
    std::string value = DumpHead(head);
    if (value.size() > kHistoryChunkBytes && head.tail.size() > 1) {
        // Seal every turn but the new one. A head from before chunks, its
        // whole history in its tail, is sealed the same way, into as many
        // chunks as it fills.
        nlohmann::json newest = std::move(head.tail.back());
        head.tail.erase(head.tail.size() - 1);
        for (auto& chunk : SplitIntoChunks(head.tail)) {
            storage_->Set(kStorageNamespace, ChunkKey(session_id, head.chunk_gen, head.chunks),
                          chunk.value);
            ++head.chunks;
        }
        head.tail = nlohmann::json::array();
        head.tail.push_back(std::move(newest));
        value = DumpHead(head);
    }
    // The commit point: until this write, the chunks just sealed are past
    // the stored count, never read, and the next seal overwrites them.
    storage_->Set(kStorageNamespace, HeadKey(session_id), value);
    shared_->generation.fetch_add(1, std::memory_order_acq_rel);
}

void CostStore::Save(const std::string& session_id, const SessionHistory& history) {
    if (storage_ == nullptr) return;  // degraded: no storage seam, no history
    const std::unique_lock<std::shared_mutex> lock(shared_->mu);
    // The generation being replaced. A head that cannot be read throws:
    // guessed at, its generation could be the one written below, over the
    // chunks it counts, before the new head commits.
    std::int64_t old_gen = 0;
    std::int64_t old_chunks = 0;
    if (const auto old = ReadHead(*storage_, session_id)) {
        old_gen = old->chunk_gen;
        old_chunks = old->chunks;
    }
    Head head;
    head.fields.parent_session_id = history.parent_session_id;
    head.fields.project_root = history.project_root;
    // A fresh generation when chunks exist: the new history is written
    // beside the old one, and the head switches between them in one write.
    head.chunk_gen = old_chunks > 0 ? old_gen + 1 : old_gen;
    nlohmann::json turns = nlohmann::json::array();
    for (const auto& record : history.turns) turns.push_back(EncodeTurn(record));
    auto chunks = SplitIntoChunks(turns);
    // The last cut stays in the head as its tail; the others are sealed.
    const std::size_t tail_from = chunks.size() > 1 ? chunks.back().first_turn : 0;
    for (std::size_t i = 0; i + 1 < chunks.size(); ++i) {
        storage_->Set(kStorageNamespace,
                      ChunkKey(session_id, head.chunk_gen, static_cast<std::int64_t>(i)),
                      chunks[i].value);
        ++head.chunks;
    }
    for (std::size_t i = tail_from; i < turns.size(); ++i) head.tail.push_back(std::move(turns[i]));
    storage_->Set(kStorageNamespace, HeadKey(session_id), DumpHead(head));
    shared_->generation.fetch_add(1, std::memory_order_acq_rel);
    if (head.chunk_gen == old_gen) return;
    // Past the commit: the new history has landed, so a failed cleanup is
    // logged, never thrown -- it only leaves chunks no head counts.
    try {
        for (std::int64_t i = 0; i < old_chunks; ++i) {
            storage_->Delete(kStorageNamespace, ChunkKey(session_id, old_gen, i));
        }
    } catch (const std::exception& error) {
        common::DefaultLogger().warn(
            "cost-tracker: deleting the replaced cost history chunks of session {} failed: {}",
            session_id, error.what());
    }
}

SessionHistory CostStore::Load(const std::string& session_id) const {
    if (storage_ == nullptr) return {};
    const std::shared_lock<std::shared_mutex> lock(shared_->mu);
    const auto head = ReadHead(*storage_, session_id);
    if (!head) return {};
    SessionHistory history = head->fields;
    for (std::int64_t i = 0; i < head->chunks; ++i) {
        const auto chunk = storage_->Get(kStorageNamespace, ChunkKey(session_id, head->chunk_gen, i));
        if (!chunk) {
            throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                     " is missing chunk " + std::to_string(i));
        }
        AppendChunk(ParseOrThrow(*chunk, session_id), session_id, i, history.turns);
    }
    AppendChunk(head->tail, session_id, head->chunks, history.turns);
    return history;
}

SessionHistory CostStore::LoadFields(const std::string& session_id) const {
    if (storage_ == nullptr) return {};
    const std::shared_lock<std::shared_mutex> lock(shared_->mu);
    auto head = ReadHead(*storage_, session_id);
    return head ? std::move(head->fields) : SessionHistory{};
}

std::vector<std::string> CostStore::SessionIds() const {
    if (storage_ == nullptr) return {};
    std::vector<std::string> ids;
    for (const auto& key : storage_->Keys(kStorageNamespace, kSessionKeyPrefix)) {
        ids.push_back(key.substr(std::string_view(kSessionKeyPrefix).size()));
    }
    return ids;
}

std::optional<FetchedRates> CostStore::GetFetchedRates(const std::string& source_name) const {
    if (storage_ == nullptr) return std::nullopt;
    const auto blob = storage_->Get(kStorageNamespace, FetchedRatesKey(source_name));
    if (!blob) return std::nullopt;
    return FetchedFromJson(*blob);
}

std::vector<std::string> CostStore::PruneFetchedRates(const std::vector<std::string>& configured) {
    std::vector<std::string> removed;
    if (storage_ == nullptr) return removed;
    // The prefix WITHOUT its slash: the snapshots stored before rate_sources
    // ("rates/fetched", "rates/fetched_openrouter" -- one the full LiteLLM
    // catalog) are no source's key, and went unread and undeleted forever.
    const std::string_view prefix(kFetchedRatesKeyPrefix);
    for (const auto& key :
         storage_->Keys(kStorageNamespace, std::string(prefix.substr(0, prefix.size() - 1)))) {
        const bool current = key.rfind(prefix, 0) == 0;
        std::string name = current ? key.substr(prefix.size()) : key;
        if (current && std::find(configured.begin(), configured.end(), name) != configured.end()) {
            continue;
        }
        if (storage_->Delete(kStorageNamespace, key)) removed.push_back(std::move(name));
    }
    std::sort(removed.begin(), removed.end());
    return removed;
}

void CostStore::SetFetchedRates(const std::string& source_name, const FetchedRates& rates) {
    if (storage_ == nullptr) return;
    // A catalog's model ids are the remote's bytes: replaced, as above,
    // rather than one stray byte failing the whole snapshot.
    storage_->Set(kStorageNamespace, FetchedRatesKey(source_name),
                  FetchedToJson(rates).dump(-1, ' ', false,
                                            nlohmann::json::error_handler_t::replace));
}

}  // namespace minimal::cost_tracker
