#include "minimal/config/discovery_cache.hpp"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/llm/json_depth.hpp"

namespace minimal::config {
namespace {

using nlohmann::json;

// Bumped when the shape below changes: an older file is then a cold start,
// not a misread.
constexpr int kFormatVersion = 1;  // NOLINT(readability-magic-numbers) -- an identifier, not a limit

json ModelToJson(const llm::DiscoveredModel& model) {
    json row{{"id", model.id}, {"metadata", model.metadata}};
    if (model.context_window_tokens) row["context_window_tokens"] = *model.context_window_tokens;
    if (model.max_tokens) row["max_tokens"] = *model.max_tokens;
    return row;
}

llm::DiscoveredModel ModelFromJson(const json& row) {
    llm::DiscoveredModel model;
    model.id = row.at("id").get<std::string>();
    if (const auto it = row.find("metadata"); it != row.end()) model.metadata = *it;
    // The bounds a live listing's parser applies (positive, and a cap an
    // int holds): a damaged or hand-edited file must not hand a session a
    // window or cap no catalog would have -- an out-of-range one is absent.
    if (const auto it = row.find("context_window_tokens");
        it != row.end() && it->is_number_integer()) {
        if (const auto window = it->get<std::int64_t>(); window > 0) {
            model.context_window_tokens = window;
        }
    }
    if (const auto it = row.find("max_tokens"); it != row.end() && it->is_number_integer()) {
        if (const auto cap = it->get<std::int64_t>();
            cap > 0 && cap <= std::numeric_limits<int>::max()) {
            model.max_tokens = static_cast<int>(cap);
        }
    }
    return model;
}

// A stored fetch time, checked before it becomes a time_point: seconds past
// what system_clock can hold would overflow (undefined), and a time in the
// future -- a clock set back, a hand edit -- would keep the listing "young"
// for the interactive refresh's throttle indefinitely. Such a listing still
// serves, as one of unknown age: the epoch, the next refresh's first pick.
std::chrono::system_clock::time_point FetchedAtFromJson(const json& value) {
    const auto seconds = value.get<std::int64_t>();
    const auto max_seconds =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::duration::max())
            .count();
    if (seconds < 0 || seconds > max_seconds) return {};
    const std::chrono::system_clock::time_point at{std::chrono::seconds(seconds)};
    return at > std::chrono::system_clock::now() ? std::chrono::system_clock::time_point{} : at;
}

// A stored validator is sent back as a request header: one a damaged file
// gives a control character would be refused by every refresh after it.
// Dropped instead -- the next refresh is unconditional.
std::string ValidatorFromJson(const json& entry, const char* key) {
    std::string value = entry.value(key, "");
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7f) return {};  // NOLINT(readability-magic-numbers) -- C0 controls and DEL
    }
    return value;
}

DiscoveryCacheFile::Record RecordFromJson(const json& entry) {
    DiscoveryCacheFile::Record record;
    record.fingerprint = entry.at("fingerprint").get<std::string>();
    record.fetched_at = FetchedAtFromJson(entry.at("fetched_at"));
    record.outcome.catalog_present = true;
    record.outcome.ok = true;
    record.outcome.metadata_unavailable = entry.value("metadata_pending", false);
    for (const auto& row : entry.at("models")) record.outcome.models.push_back(ModelFromJson(row));
    record.outcome.validators.etag = ValidatorFromJson(entry, "etag");
    record.outcome.validators.last_modified = ValidatorFromJson(entry, "last_modified");
    if (const auto it = entry.find("catalog_efforts"); it != entry.end()) {
        record.outcome.catalog_efforts =
            it->get<std::map<std::string, std::vector<std::string>>>();
    }
    return record;
}

json RecordToJson(const DiscoveryCacheFile::Record& record) {
    json models = json::array();
    for (const auto& model : record.outcome.models) models.push_back(ModelToJson(model));
    return json{{"fingerprint", record.fingerprint},
                {"fetched_at", std::chrono::duration_cast<std::chrono::seconds>(
                                   record.fetched_at.time_since_epoch())
                                   .count()},
                {"metadata_pending", record.outcome.metadata_unavailable},
                {"models", std::move(models)},
                {"catalog_efforts", record.outcome.catalog_efforts},
                {"etag", record.outcome.validators.etag},
                {"last_modified", record.outcome.validators.last_modified}};
}

// FNV-1a, 64-bit: stable across builds and platforms (std::hash is not
// promised to be), and only an identity, never a secret's protection.
// The offset basis and prime are the algorithm's published parameters.
std::string Fnv1a64Hex(const std::string& text) {
    // NOLINTBEGIN(readability-magic-numbers) -- FNV-1a 64-bit (IETF draft-eastlake-fnv)
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : text) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    char out[17];  // 16 hex digits of 64 bits, and the terminator
    // NOLINTEND(readability-magic-numbers)
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(hash));
    return out;
}

}  // namespace

DiscoveryCacheFile::DiscoveryCacheFile(std::filesystem::path path) : path_(std::move(path)) {
    const auto read = common::ReadFile(path_, kMaxDiscoveryCacheBytes);
    if (read.status == common::ReadFileResult::Status::kNotFound) return;
    try {
        if (!read.ok()) throw std::runtime_error(read.error);
        if (!llm::JsonDepthWithinLimit(read.contents)) throw std::runtime_error("nested too deeply");
        const json doc = json::parse(read.contents);
        if (doc.value("version", 0) != kFormatVersion) {
            throw std::runtime_error("an unknown format version");
        }
        std::map<std::string, Record> loaded;
        for (const auto& [name, entry] : doc.at("providers").items()) {
            loaded.emplace(name, RecordFromJson(entry));
        }
        records_ = std::move(loaded);
    } catch (const std::exception& error) {
        // A cold start, not a failed one: the next good fetch rewrites it.
        common::DefaultLogger().warn(
            "model discovery cache {} is unreadable ({}); ignoring it -- model lists are "
            "fetched again",
            path_.string(), error.what());
    }
}

std::optional<DiscoveryCacheFile::Record> DiscoveryCacheFile::Find(
    const std::string& provider, const std::string& fingerprint) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(provider);
    if (it == records_.end() || it->second.fingerprint != fingerprint) return std::nullopt;
    return it->second;
}

void DiscoveryCacheFile::Store(const std::string& provider, Record record) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::optional<Record> previous;
    if (const auto it = records_.find(provider); it != records_.end()) previous = it->second;
    records_.insert_or_assign(provider, std::move(record));
    if (WriteLocked()) return;
    // Not written (too large to keep, or not serializable): the provider's
    // previous record (what the file on disk still holds) stands, and the
    // others' later writes go through.
    if (previous) {
        records_.insert_or_assign(provider, std::move(*previous));
    } else {
        records_.erase(provider);
    }
}

void DiscoveryCacheFile::Revalidated(const std::string& provider, const std::string& fingerprint,
                                     std::chrono::system_clock::time_point fetched_at,
                                     const llm::CatalogValidators& validators) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(provider);
    if (it == records_.end() || it->second.fingerprint != fingerprint) return;
    const auto kept_at = it->second.fetched_at;
    const llm::CatalogValidators kept_validators = it->second.outcome.validators;
    it->second.fetched_at = fetched_at;
    it->second.outcome.validators.Update(validators);
    if (WriteLocked()) return;
    // Not written: the record stays what the file on disk holds, as Store's
    // does -- memory never runs ahead of the file it stands for.
    it->second.fetched_at = kept_at;
    it->second.outcome.validators = kept_validators;
}

void DiscoveryCacheFile::Retain(const std::map<std::string, std::string>& current) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = records_.begin(); it != records_.end();) {
        const auto kept = current.find(it->first);
        it = kept != current.end() && kept->second == it->second.fingerprint ? std::next(it)
                                                                            : records_.erase(it);
    }
}

std::string DiscoveryCacheFile::Fingerprint(const ProviderEntry& entry) {
    return Fnv1a64Hex(entry.backend + '\n' + entry.connection.base_url + '\n' +
                      entry.connection.dialect);
}

bool DiscoveryCacheFile::WriteLocked() const {
    std::string text;
    try {
        json providers = json::object();
        for (const auto& [name, record] : records_) providers[name] = RecordToJson(record);
        const json doc{{"version", kFormatVersion}, {"providers", std::move(providers)}};
        // A listing's strings are a remote's: invalid UTF-8 is replaced
        // rather than thrown at the writer.
        text = doc.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("model discovery cache {} not written: {}", path_.string(),
                                     error.what());
        // Nothing was written: the caller drops what it just changed.
        return false;
    }
    // The reader refuses a file past this bound as unreadable, so writing
    // one would cost every later server a cold start: the file on disk (an
    // older, smaller state) stays instead, and this server keeps serving
    // what it holds in memory.
    if (text.size() > kMaxDiscoveryCacheBytes) {
        common::DefaultLogger().warn(
            "model discovery cache {} not written: {} bytes is past the {}-byte limit",
            path_.string(), text.size(), kMaxDiscoveryCacheBytes);
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    // Owner-only from the temp file's creation on, whatever mode an existing
    // file had, and never through a symlink at the path.
    const auto outcome = common::write_owner_only_file(path_, text);
    if (!outcome.ok) {
        common::DefaultLogger().warn("model discovery cache {} not written: {}", path_.string(),
                                     outcome.error);
    }
    return true;
}

}  // namespace minimal::config
