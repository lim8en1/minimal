#pragma once

// The metadata catalog over Hugging Face: core's MetadataCatalog seam
// (minimal/llm/metadata_catalog.hpp), registered as a fallback ranked after
// the others (kFallbackPriority): it answers only what they leave open.
//
// WHAT IT ANSWERS. Only a query with an artifact hint (MetadataQuery::
// artifact: the weights a self-hosted server runs, which its listing names)
// is looked up; any other is a final miss at once, with no request -- a
// platform's model id is no repository name, and guessing one for every
// cloud model would be a search per model. The hint's upstream repository
// (hf_repo.hpp) gives its chat template, and the template (hf_template.hpp)
// the ladder: its effort values, and "none" when it can switch thinking
// off. No window, no cap. A template that says neither is a final miss.
//
// FETCHING IS LAZY AND PER MODEL. Nothing happens at registration. The
// first lookup reads the stored answers (kStoreFileName in the plugin's data
// dir); a model with none is looked up then, on the lookup's own thread (a
// listing fetch, which holds the server already): a search and the chosen
// repository's model info, two or three small requests, one model at a
// time. Its answer -- the repository, or that there is none -- is stored. A
// stored answer older than refresh_interval is checked again at its next
// lookup: the repository's model info, conditional on its ETag (an
// unchanged one costs a 304); a repository gone, or none found before, is
// searched for again.
//
// FAILURE IS NO ANSWER, YET. Offline, or answered with anything but a
// result (rate-limited, a server error, a refused search, a body that does
// not parse), a lookup answers from its stored answer however old, or else
// "unavailable" -- core asks again later instead of remembering the miss.
// Only an answering search with nothing of that name, or a repository
// answering "not there" (401/403/404/410), is a final miss.
// The failure is logged once (again only after a success), and for
// kRetryAfterFailure no lookup asks the network: a listing of tens of models
// costs one timeout, not tens.
//
// THREADING. Lookups run on session workers and the command pool at once.
// The answers are a map under a mutex; requests are serialized on their own
// mutex (one model at a time; a lookup that waited finds the answer the
// one before it stored). Shutdown() abandons the request in flight and
// waits it out, so nothing writes the stored file after it.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "hf_settings.hpp"
#include "hf_template.hpp"
#include "minimal/llm/metadata_catalog.hpp"
#include "minimal/llm/policy.hpp"
#include "minimal/net/http_client.hpp"

namespace minimal::metadata_huggingface {

// After every other metadata catalog: the order is models.dev, then this.
inline constexpr int kFallbackPriority = llm::kDefaultMetadataFallbackPriority + 1;

// The file in the plugin's data dir the answers are stored in: one document
// written whole, as an atomic file write.
inline constexpr const char* kStoreFileName = "answers.json";

// One GET of `url`, conditional on `stored` (empty: unconditional): the
// response's status, body and validators, whatever the status. Throws
// std::exception on a failure below HTTP. `stop` returning true abandons it.
struct Fetched {
    int status = 0;
    std::string body;
    net::HttpValidators validators;
};
using Fetcher = std::function<Fetched(const std::string& url, const net::HttpValidators& stored,
                                      const std::function<bool()>& stop)>;

// Unix seconds now; injectable so a test can age a stored answer.
using Clock = std::function<std::int64_t()>;

// The real request, bounded by `timeout` and kMaxResponseBytes.
Fetcher HttpFetcher(std::chrono::milliseconds timeout);

std::int64_t SystemNow();

// One model's stored answer.
struct StoredAnswer {
    std::string name;           // the model name looked up, as the hint gave it
    std::string repo;           // its upstream repository; empty: none found
    std::string etag;           // the repository's model info's, for the next check
    std::int64_t fetched_at = 0;  // unix seconds of the lookup or check
    bool thinking_toggle = false;
    std::vector<std::string> efforts;
};

class HuggingFaceCatalog final : public llm::MetadataCatalog {
public:
    // `store_file` may be empty: answers then live in memory only.
    HuggingFaceCatalog(Settings settings, std::filesystem::path store_file, Fetcher fetch,
                       Clock now = SystemNow);
    ~HuggingFaceCatalog() override;

    HuggingFaceCatalog(const HuggingFaceCatalog&) = delete;
    HuggingFaceCatalog& operator=(const HuggingFaceCatalog&) = delete;

    llm::MetadataResult Lookup(const llm::MetadataQuery& query,
                               llm::MetadataMatch match) const override;

    // Abandons the request in flight and waits it out. Lookups after it
    // answer from what is held and ask nothing. Idempotent.
    void Shutdown();

private:
    // A fresh answer for `name` from the network, given what is stored for
    // it; throws on a failure worth retrying (see FAILURE above).
    StoredAnswer Resolve(const std::string& name, const StoredAnswer* previous) const;
    // One request: a success, a 304 to a conditional one, or a repository's
    // "not there"; throws on anything else, and once shutting down.
    Fetched Get(const std::string& url, const net::HttpValidators& stored) const;
    bool Fresh(const StoredAnswer& answer) const;
    bool BackingOffLocked() const;
    void LoadStoredLocked() const;
    void StoreLocked() const;

    const Settings settings_;
    const std::filesystem::path store_file_;
    const Fetcher fetch_;
    const Clock now_;

    mutable std::mutex mutex_;  // guards every member below but the atomic
    mutable bool loaded_ = false;
    mutable std::map<std::string, StoredAnswer> answers_;  // by lowercased name
    mutable std::optional<std::int64_t> failed_at_;
    mutable bool failure_logged_ = false;

    mutable std::mutex fetch_mutex_;  // one lookup on the network at a time
    std::atomic<bool> stopping_{false};
};

}  // namespace minimal::metadata_huggingface
