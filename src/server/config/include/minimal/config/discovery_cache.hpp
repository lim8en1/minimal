#pragma once

// Persisted discovery listings: <data dir>/model-discovery.json.
//
// WHY: the server exits a few seconds after its last client, so nearly every
// TUI start and every `minimal run` meets a fresh process. With listings held
// only in memory, each of those re-fetched every discover-entry's catalog
// before it could resolve a discovered default -- seconds per start against a
// slow /models, and a 429 waiting to happen against a shared one. The last
// good listing per provider is kept here instead: a fresh server serves it at
// once, and only an interactive client's start (throttled by
// kDiscoveryRefreshMinAge) or ctrl+r fetches a newer one.
//
// What is stored is a fetch's outcome as published -- the listed rows, the
// metadata catalog's ladder fill, and the response's ETag / Last-Modified for
// the next refresh to revalidate with -- never a connection: no api key, header or
// option. Each provider's record is keyed by its name AND a fingerprint of
// the entry's backend, url and dialect, so an edited providers.json entry
// does not serve the old endpoint's listing. Only a successful fetch is ever
// written: a failed one leaves the last good record on disk.
//
// Never fatal: a missing, unreadable, oversized or corrupt file is a cold
// start (warned when it exists), and a failed write is warned and dropped --
// the next good fetch writes again. A record's fetch time past the clock's
// range or in the future reads as the epoch (the listing serves, and is the
// next refresh's), and a stored validator with a control character is
// dropped (the next refresh is unconditional).

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "minimal/config/providers_types.hpp"

namespace minimal::config {

class DiscoveryCacheFile {
public:
    struct Record {
        std::string fingerprint;
        std::chrono::system_clock::time_point fetched_at;
        DiscoveryOutcome outcome;  // ok, catalog_present; models and ladder fill
    };

    // Loads `path` (see the file comment for what is tolerated).
    explicit DiscoveryCacheFile(std::filesystem::path path);

    // The provider's record when one is stored for this fingerprint.
    std::optional<Record> Find(const std::string& provider, const std::string& fingerprint) const;
    // Replaces the provider's record and rewrites the file (temp + rename,
    // mode 0600 even over an existing file, a symlink at the path replaced
    // and never followed). A failed write is warned, never thrown.
    void Store(const std::string& provider, Record record);
    // A revalidation found the stored listing unchanged: restarts its age
    // and updates its validators by the response's (per field: one the
    // response leaves out stands), keeping its rows. Rewrites the file; a
    // record stored for another fingerprint is left alone, and one not
    // written (WriteLocked false) keeps its previous age and validators.
    void Revalidated(const std::string& provider, const std::string& fingerprint,
                     std::chrono::system_clock::time_point fetched_at,
                     const llm::CatalogValidators& validators);
    // Forgets every record but those of `current` (provider name -> its
    // entry's Fingerprint): a provider no longer in providers.json, or one
    // whose endpoint was edited, so the next write drops it. In memory only.
    void Retain(const std::map<std::string, std::string>& current);

    // The entry's endpoint identity as persisted: backend, url and dialect,
    // hashed -- a url may carry userinfo, and the file keeps no connection.
    static std::string Fingerprint(const ProviderEntry& entry);

    const std::filesystem::path& path() const { return path_; }

private:
    // False when the records could not be serialized or are past the file's
    // size bound, so nothing was written: the caller drops what it just
    // changed, or every later write -- any provider's -- would stay past it
    // too. True once written, or once a write the filesystem refused was
    // warned (the records fit; the next write tries again).
    bool WriteLocked() const;

    const std::filesystem::path path_;
    mutable std::mutex mutex_;  // guards records_ and serializes writes
    std::map<std::string, Record> records_;
};

}  // namespace minimal::config
