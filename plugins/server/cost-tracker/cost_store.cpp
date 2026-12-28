#include "cost_store.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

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
        if (const auto* field = Field(*provider, kProviderNameKey, &Json::is_string, session_id)) {
            turn.provider.name = field->get<std::string>();
        }
        if (const auto* field = Field(*provider, kProviderHostKey, &Json::is_string, session_id)) {
            turn.provider.host = field->get<std::string>();
        }
        if (const auto* field =
                Field(*provider, kProviderPortKey, &Json::is_number_integer, session_id)) {
            // A port, or corruption.
            const auto port = field->get<std::int64_t>();
            if (port < 0 || port > kMaxPort) {
                throw std::runtime_error("cost-tracker: stored turn for session " + session_id +
                                         " has a malformed \"" + kProviderPortKey + "\"");
            }
            turn.provider.port = static_cast<int>(port);
        }
        if (const auto* field =
                Field(*provider, kProviderListedKey, &Json::is_object, session_id)) {
            turn.provider.listed = RateFromJson(*field);
        }
    }
    return turn;
}

}  // namespace

namespace {

// One write counter per storage, shared by every CostStore over it: a cache
// keyed on one store's generation must see writes made through another.
// Storages live for the process, so the map only grows by the handful there
// are.
std::shared_ptr<std::atomic<std::uint64_t>> GenerationFor(const plugins::PluginStorage* storage) {
    static std::mutex mtx;
    static std::map<const plugins::PluginStorage*, std::shared_ptr<std::atomic<std::uint64_t>>>
        generations;
    std::lock_guard<std::mutex> lock(mtx);
    auto& slot = generations[storage];
    if (!slot) slot = std::make_shared<std::atomic<std::uint64_t>>(0);
    return slot;
}

}  // namespace

CostStore::CostStore(plugins::PluginStorage* storage)
    : storage_(storage), history_generation_(GenerationFor(storage)) {}

void CostStore::AppendTurn(const std::string& session_id, const std::string& parent_session_id,
                           const std::string& project_root, const TurnRecord& turn) {
    if (storage_ == nullptr) return;  // degraded: no storage seam, no history
    if (session_id.empty()) {
        // An empty id would store under the degenerate key "session:" --
        // visible to every enumeration and shared by every caller that
        // forgot its id. Same guard checklist_store applies.
        throw std::runtime_error("cost-tracker: no session to record the turn under");
    }
    SessionHistory history = Load(session_id);
    // The first recorded turn pins the parent and the project: both are
    // properties of the session, and SessionInfo repeats them identically on
    // every later OnTurnCompleted anyway. A blob from before project_root
    // existed gains it on its next turn.
    if (history.parent_session_id.empty() && !parent_session_id.empty()) {
        history.parent_session_id = parent_session_id;
    }
    if (history.project_root.empty() && !project_root.empty()) {
        history.project_root = project_root;
    }
    history.turns.push_back(turn);
    Save(session_id, history);
}

void CostStore::Save(const std::string& session_id, const SessionHistory& history) {
    if (storage_ == nullptr) return;  // degraded: no storage seam, no history
    nlohmann::json document = nlohmann::json::object();
    document[kParentKey] = history.parent_session_id;
    document[kProjectKey] = history.project_root;
    nlohmann::json turns = nlohmann::json::array();
    for (const auto& record : history.turns) turns.push_back(EncodeTurn(record));
    document[kTurnsKey] = std::move(turns);
    storage_->Set(kStorageNamespace, kSessionKeyPrefix + session_id, document.dump());
    history_generation_->fetch_add(1, std::memory_order_acq_rel);
}

SessionHistory CostStore::Load(const std::string& session_id) const {
    if (storage_ == nullptr) return {};
    const auto existing = storage_->Get(kStorageNamespace, kSessionKeyPrefix + session_id);
    if (!existing) return {};
    const nlohmann::json document = ParseOrThrow(*existing, session_id);
    SessionHistory history = DecodeHistory(document, session_id);
    if (const auto it = document.find(kTurnsKey); it != document.end()) {
        if (!it->is_array()) {
            throw std::runtime_error("cost-tracker: stored history for session " + session_id +
                                     " has a malformed \"turns\"");
        }
        for (const auto& entry : *it) history.turns.push_back(DecodeTurn(entry, session_id));
    }
    return history;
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
    storage_->Set(kStorageNamespace, FetchedRatesKey(source_name), FetchedToJson(rates).dump());
}

}  // namespace minimal::cost_tracker
