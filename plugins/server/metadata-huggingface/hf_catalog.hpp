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
// dir); a model with none is looked up then, on the lookup's own thread, as
// a core.pending_tasks task of kind kModelMetadata: the server's exit
// cancels it, which abandons the request, rather than waiting out its
// timeout on a thread the exit joins. A search and the chosen
// repository's model info (and a GGUF copy's, below), two to four small
// requests, one model at a time. Its answer -- the repository, or that there is none -- is stored. A
// stored answer older than refresh_interval is checked again at its next
// lookup: the repository's model info, conditional on its ETag (an
// unchanged one costs a 304); a repository gone, or none found before, is
// searched for again.
//
// AN UPSTREAM WITHOUT A TEMPLATE (a Mistral-format repository: params.json,
// tekken.json, no chat template) lends one from its GGUF copy (hf_repo.hpp,
// PickGgufCopy), chosen from the search's results: the copy's model info with
// expand[]=gguf, the template Hugging Face extracted from its model file --
// a few KB of JSON; no model file is ever downloaded. Its relation to the
// upstream is checked again on that model info. A stale answer from a copy
// checks the upstream (still without a template?) and then the copy, each
// conditional on its own ETag.
//
// FAILURE IS NO ANSWER, YET. Offline, or answered with anything but a
// result (rate-limited, a server error, a refused search, a body that does
// not parse), a lookup answers from its stored answer however old, or else
// "unavailable" -- core asks again later instead of remembering the miss.
// Of the failures, only an answering search with nothing of that name, or a
// repository answering "not there" (401/403/404/410), is a final miss --
// beside a repository found whose template says nothing.
// The failure is logged once (again only after a success), and for
// kRetryAfterFailure no lookup asks the network: a listing of tens of models
// costs one timeout, not tens.
//
// THREADING. Lookups run on session workers and the command pool at once.
// The answers are a map under a mutex; requests are serialized on their own
// mutex (one model at a time; a lookup that waited finds the answer the
// one before it stored). Shutdown() abandons the request in flight and
// waits it out, so nothing writes the stored file after it; the task's
// cancel abandons it too, without waiting.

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

#include <nlohmann/json.hpp>

#include "hf_settings.hpp"
#include "hf_template.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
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
    // The repository whose chat template was read: `repo`, or the GGUF copy
    // that lends one to an upstream without; empty: neither has one.
    std::string template_repo;
    std::string template_etag;  // the copy's model info's; empty for `repo`'s own
    std::int64_t fetched_at = 0;  // unix seconds of the lookup or check
    bool thinking_toggle = false;
    std::vector<std::string> efforts;
};

class HuggingFaceCatalog final : public llm::MetadataCatalog {
public:
    // `store_file` may be empty: answers then live in memory only. `tasks`
    // (core.pending_tasks) may be null: a lookup is then no task, and only
    // Shutdown() abandons it.
    HuggingFaceCatalog(Settings settings, std::filesystem::path store_file, Fetcher fetch,
                       Clock now = SystemNow, lifetime::PendingTaskService* tasks = nullptr);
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
    // `next` (its repo and etag set) completed from the upstream's model
    // info: its own template, else its GGUF copy's. `pages`: the search's,
    // when one was made (else made here, if a copy is needed). `log`: say
    // what was found.
    StoredAnswer FromUpstream(StoredAnswer next, const nlohmann::json& info, std::vector<nlohmann::json>& pages,
                              bool log) const;
    StoredAnswer FromCopy(StoredAnswer next, std::vector<nlohmann::json>& pages, bool log) const;
    // The stored copy's template checked again (conditional on its ETag);
    // nullopt when the copy no longer lends one.
    std::optional<StoredAnswer> CheckCopy(const StoredAnswer& previous, StoredAnswer next) const;
    // One request: a success, a 304 to a conditional one, or a repository's
    // "not there"; throws on anything else, and once abandoned.
    Fetched Get(const std::string& url, const net::HttpValidators& stored) const;
    // Shutting down, or the lookup's task cancelled (fetch_mutex_ held).
    bool AbandonedLocked() const;
    bool Fresh(const StoredAnswer& answer) const;
    bool BackingOffLocked() const;
    void LoadStoredLocked() const;
    void StoreLocked() const;

    const Settings settings_;
    const std::filesystem::path store_file_;
    const Fetcher fetch_;
    const Clock now_;
    lifetime::PendingTaskService* const tasks_;

    mutable std::mutex mutex_;  // guards the members below, up to fetch_mutex_
    mutable bool loaded_ = false;
    mutable std::map<std::string, StoredAnswer> answers_;  // by lowercased name
    mutable std::optional<std::int64_t> failed_at_;
    mutable bool failure_logged_ = false;

    mutable std::mutex fetch_mutex_;  // one lookup on the network at a time
    // The task of the lookup holding fetch_mutex_, which guards it; null
    // when there is none (no task service).
    mutable const lifetime::PendingTask* task_ = nullptr;
    std::atomic<bool> stopping_{false};
};

}  // namespace minimal::metadata_huggingface
