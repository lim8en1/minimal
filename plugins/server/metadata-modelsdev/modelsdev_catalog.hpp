#pragma once

// The metadata catalog over models.dev: core's MetadataCatalog seam
// (minimal/llm/metadata_catalog.hpp), registered as a fallback so it answers
// for every backend kind.
//
// FETCHING IS LAZY. Nothing happens at registration: the first Lookup reads
// the copy stored in the plugin's data dir (kStoreFileName), or, with none,
// downloads the catalog
// right then (bounded by fetch_timeout) -- a server whose config never needs
// metadata never touches the network. Concurrent first lookups wait on the
// one download.
//
// THE STORED COPY IS REFRESHED in the background, the cost-tracker rates
// pattern: a lookup that finds the copy older than refresh_interval answers
// from it and starts one download on a plugin-owned thread; the new copy
// replaces the old (in memory and on disk) when it arrives whole. That
// download is a core.pending_tasks task while it runs, as cost-tracker's is:
// the server neither exits under it nor waits past it, and its cancel signal
// (the server stopping) abandons it. A first-use download runs on the
// lookup's own thread, which holds the server already (a session, a call, or
// the discovery warm-up's own task).
//
// FAILURE IS NO ANSWER, YET. Offline, a refused download or an unreadable
// document leaves the stored copy in force, or, with none, makes every
// lookup answer "unavailable" -- a listing is never failed, and core asks
// again later instead of remembering the miss. The failure is logged
// once (again only after a success); with nothing stored, the next download
// waits kRetryAfterFailure, so a listing of hundreds of models costs one
// timeout, not hundreds.
//
// THREADING. Lookup runs on session workers and the command pool at once;
// the index is immutable and swapped whole under a mutex, so a lookup holds
// it by shared_ptr without a lock. Downloads are serialized on their own
// mutex. Shutdown() (from minimal_plugin_shutdown) abandons the download in
// flight and joins the refresh thread, so nothing writes the stored copy
// after it.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/net/http_client.hpp"
#include "modelsdev_index.hpp"
#include "modelsdev_settings.hpp"

namespace minimal::metadata_modelsdev {

inline constexpr const char* kCatalogUrl = "https://models.dev/api.json";

// The file in the plugin's data dir the translated catalog is stored in. A
// file, not a PluginStorage value: it is past that store's per-value quota.
inline constexpr const char* kStoreFileName = "catalog.json";

// One download of the catalog document, conditional on `stored` (the held
// copy's validators; empty = unconditional): a 2xx response's body handed to
// `body` as it arrives, and its validators, or not_modified (no body) when
// the document is unchanged. Throws std::exception on anything else, what
// `body` threw included. `stop` returning true abandons it.
struct Fetched {
    bool not_modified = false;
    net::HttpValidators validators;
};
using Fetcher = std::function<Fetched(const net::HttpValidators& stored,
                                      const std::function<bool()>& stop,
                                      const net::HttpBodyChunkSink& body)>;

// Unix seconds now; injectable so a test can age the stored copy.
using Clock = std::function<std::int64_t()>;

// The real download: GET kCatalogUrl, bounded by `timeout` and
// kMaxCatalogBytes.
Fetcher HttpFetcher(std::chrono::milliseconds timeout);

std::int64_t SystemNow();

class ModelsDevCatalog final : public llm::MetadataCatalog {
public:
    // `store_file` (the plugin's data dir / kStoreFileName) may be empty:
    // the catalog then lives in memory only and is downloaded at the first
    // lookup of each server run. `tasks` may be null: then a background
    // refresh holds nothing up.
    ModelsDevCatalog(Settings settings, std::filesystem::path store_file, Fetcher fetch,
                     Clock now = SystemNow, lifetime::PendingTaskService* tasks = nullptr);
    ~ModelsDevCatalog() override;

    ModelsDevCatalog(const ModelsDevCatalog&) = delete;
    ModelsDevCatalog& operator=(const ModelsDevCatalog&) = delete;

    // Unavailable while nothing is held (see FAILURE above); a stored copy,
    // however old, answers.
    llm::MetadataResult Lookup(const llm::MetadataQuery& query,
                               llm::MetadataMatch match) const override;

    // Abandons a download in flight and joins the refresh thread. Lookups
    // after it answer from what is held, and start no download. Idempotent.
    void Shutdown();

private:
    // The index to answer from (null: none), loading the stored copy or
    // downloading on first use, and starting a background refresh when the
    // copy is stale.
    std::shared_ptr<const ModelsDevIndex> Current() const;
    // One download, translated, stored and published. False on failure
    // (logged once). `only_if_missing`: the first-use download, skipped
    // when a concurrent one already answered. `task`, the background
    // refresh's: its cancel signal abandons the download too.
    bool Refresh(bool only_if_missing, const lifetime::PendingTask* task = nullptr) const;
    void StartBackgroundRefreshLocked() const;
    void LoadStoredLocked() const;
    // A recent failed download still holds off the next; mutex_ held.
    bool BackingOffLocked(std::int64_t now) const;
    void NoteOnce(const std::string& note) const;

    const Settings settings_;
    const std::filesystem::path store_file_;
    const Fetcher fetch_;
    const Clock now_;
    lifetime::PendingTaskService* const tasks_;

    mutable std::mutex mutex_;  // guards every member below but the atomics
    mutable bool loaded_ = false;
    mutable std::shared_ptr<const ModelsDevIndex> index_;
    mutable std::int64_t fetched_at_ = 0;  // unix seconds of index_'s download or revalidation
    mutable net::HttpValidators validators_;  // index_'s document's, for the next refresh
    mutable std::optional<std::int64_t> failed_at_;
    mutable bool failure_logged_ = false;
    mutable std::set<std::string> noted_;
    mutable std::thread refresher_;

    mutable std::mutex fetch_mutex_;  // one download at a time
    mutable std::atomic<bool> refreshing_{false};
    std::atomic<bool> stopping_{false};
};

}  // namespace minimal::metadata_modelsdev
