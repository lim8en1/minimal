#include "minimal/config/discovery_cache.hpp"

#include <cstdint>
#include <cstdio>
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
    if (const auto it = row.find("context_window_tokens"); it != row.end()) {
        model.context_window_tokens = it->get<std::int64_t>();
    }
    if (const auto it = row.find("max_tokens"); it != row.end()) model.max_tokens = it->get<int>();
    return model;
}

DiscoveryCacheFile::Record RecordFromJson(const json& entry) {
    DiscoveryCacheFile::Record record;
    record.fingerprint = entry.at("fingerprint").get<std::string>();
    record.fetched_at = std::chrono::system_clock::time_point(
        std::chrono::seconds(entry.at("fetched_at").get<std::int64_t>()));
    record.outcome.catalog_present = true;
    record.outcome.ok = true;
    record.outcome.metadata_unavailable = entry.value("metadata_pending", false);
    for (const auto& row : entry.at("models")) record.outcome.models.push_back(ModelFromJson(row));
    record.outcome.validators.etag = entry.value("etag", "");
    record.outcome.validators.last_modified = entry.value("last_modified", "");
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
    records_.insert_or_assign(provider, std::move(record));
    WriteLocked();
}

void DiscoveryCacheFile::Revalidated(const std::string& provider, const std::string& fingerprint,
                                     std::chrono::system_clock::time_point fetched_at,
                                     const llm::CatalogValidators& validators) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = records_.find(provider);
    if (it == records_.end() || it->second.fingerprint != fingerprint) return;
    it->second.fetched_at = fetched_at;
    if (!validators.empty()) it->second.outcome.validators = validators;
    WriteLocked();
}

void DiscoveryCacheFile::Retain(const std::set<std::string>& providers) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = records_.begin(); it != records_.end();) {
        it = providers.count(it->first) != 0 ? std::next(it) : records_.erase(it);
    }
}

std::string DiscoveryCacheFile::Fingerprint(const ProviderEntry& entry) {
    return Fnv1a64Hex(entry.backend + '\n' + entry.connection.base_url + '\n' +
                      entry.connection.dialect);
}

void DiscoveryCacheFile::WriteLocked() const {
    json providers = json::object();
    for (const auto& [name, record] : records_) providers[name] = RecordToJson(record);
    const json doc{{"version", kFormatVersion}, {"providers", std::move(providers)}};
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    constexpr auto kOwnerOnly =
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    const auto outcome = common::write_file(path_, doc.dump(), kOwnerOnly);
    if (!outcome.ok) {
        common::DefaultLogger().warn("model discovery cache {} not written: {}", path_.string(),
                                     outcome.error);
        return;
    }
    // write_file keeps an existing file's mode; this one is ours and stays
    // owner-only whatever it was found with.
    std::filesystem::permissions(path_, kOwnerOnly, std::filesystem::perm_options::replace, ec);
}

}  // namespace minimal::config
