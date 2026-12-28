#include "modelsdev_catalog.hpp"

#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/http_status.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/net/http_client.hpp"
#include "policy.hpp"

namespace minimal::metadata_modelsdev {

using nlohmann::json;

Fetcher HttpFetcher(std::chrono::milliseconds timeout) {
    return [timeout](const net::HttpValidators& stored, const std::function<bool()>& stop) {
        net::HttpRequest request;
        request.url = kCatalogUrl;
        request.request_timeout = timeout;
        // Counted decoded: the document arrives compressed (~0.9 MB of gzip
        // for ~7.5 MB of JSON) and must still fit the bound once inflated.
        request.max_response_bytes = kMaxCatalogBytes;
        request.should_abort = stop;
        // models.dev sends an ETag: an unchanged catalog costs a 304.
        request.validators = stored;
        net::HttpResponse response = net::HttpClient{}.Get(request);
        Fetched fetched;
        fetched.validators = response.validators();
        if (response.not_modified() && !stored.empty()) {
            fetched.not_modified = true;
            return fetched;
        }
        if (!common::IsSuccessStatus(response.status)) {
            throw std::runtime_error("HTTP " + std::to_string(response.status));
        }
        fetched.body = std::move(response.body);
        return fetched;
    };
}

std::int64_t SystemNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

ModelsDevCatalog::ModelsDevCatalog(Settings settings, plugins::PluginStorage* storage,
                                   Fetcher fetch, Clock now, lifetime::PendingTaskService* tasks)
    : settings_(settings),
      storage_(storage),
      fetch_(std::move(fetch)),
      now_(std::move(now)),
      tasks_(tasks) {}

ModelsDevCatalog::~ModelsDevCatalog() { Shutdown(); }

void ModelsDevCatalog::Shutdown() {
    stopping_ = true;
    // Taken out under the lock, joined outside it: the refresh publishes its
    // result under the same lock.
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker = std::move(refresher_);
    }
    if (worker.joinable()) worker.join();
    // A first-use download runs on a lookup's own thread, not the
    // refresher's: every download holds fetch_mutex_, so taking it waits
    // that one out (stopping_ has already abandoned it), and any later one
    // sees stopping_ before it starts. Nothing touches storage after this.
    const std::lock_guard<std::mutex> fetch_lock(fetch_mutex_);
}

llm::MetadataResult ModelsDevCatalog::Lookup(const llm::MetadataQuery& query,
                                             llm::MetadataMatch match) const {
    const std::shared_ptr<const ModelsDevIndex> index = Current();
    // No data to consult (offline, a failed download, shutting down): not a
    // final answer, so the caller asks again once there may be some.
    if (!index) return llm::MetadataResult{std::nullopt, true};
    LookupResult result = index->Lookup(query, match);
    if (!result.note.empty()) NoteOnce(result.note);
    return llm::MetadataResult{std::move(result.answer), false};
}

std::shared_ptr<const ModelsDevIndex> ModelsDevCatalog::Current() const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // After Shutdown the host's storage may be gone: never read it then.
        if (!loaded_ && !stopping_) {
            loaded_ = true;
            LoadStoredLocked();
        }
        const std::int64_t now = now_();
        const bool backing_off =
            failed_at_.has_value() && now - *failed_at_ < kRetryAfterFailure.count();
        if (index_) {
            const std::int64_t age = now - fetched_at_;
            const std::int64_t interval =
                std::chrono::duration_cast<std::chrono::seconds>(settings_.refresh_interval).count();
            if (age >= interval && !backing_off && !stopping_ && !refreshing_) {
                StartBackgroundRefreshLocked();
            }
            return index_;
        }
        if (backing_off || stopping_) return nullptr;
    }
    // Nothing held: this lookup downloads, and concurrent ones wait for it.
    (void)Refresh(/*only_if_missing=*/true);
    std::lock_guard<std::mutex> lock(mutex_);
    return index_;
}

void ModelsDevCatalog::LoadStoredLocked() const {
    if (storage_ == nullptr) return;
    try {
        const auto raw = storage_->Get(kPluginName, kStorageKey);
        if (!raw) return;
        if (!llm::JsonDepthWithinLimit(*raw)) throw std::runtime_error("nested too deeply");
        const json stored = json::parse(*raw);
        auto index = std::make_shared<const ModelsDevIndex>(ModelsDevIndex::FromStored(stored));
        if (index->ModelCount() == 0) throw std::runtime_error("it lists no models");
        const auto at = stored.find("fetched_at");
        // No timestamp reads as ancient: the copy is used and refreshed.
        fetched_at_ = at != stored.end() && at->is_number_integer() ? at->get<std::int64_t>() : 0;
        validators_.etag = stored.value("etag", "");
        validators_.last_modified = stored.value("last_modified", "");
        index_ = std::move(index);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn(
            "{}: the stored models.dev catalog is unreadable ({}); downloading it again",
            kPluginName, error.what());
    }
}

void ModelsDevCatalog::StartBackgroundRefreshLocked() const {
    // A previous refresh cleared refreshing_ as its last act: joining it
    // waits only for its thread to exit.
    if (refresher_.joinable()) refresher_.join();
    refreshing_ = true;
    try {
        // Begun before the thread, so the server is held from the moment
        // the refresh is decided; the worker drops it when the download is
        // over.
        std::shared_ptr<lifetime::PendingTask> task;
        if (tasks_ != nullptr) task = tasks_->Begin(std::string(kPluginName) + ": catalog refresh");
        refresher_ = std::thread([this, task = std::move(task)] {
            // Nothing may escape a thread body (std::terminate takes the
            // server down); Refresh logs its own failures.
            try {
                (void)Refresh(/*only_if_missing=*/false, task.get());
            } catch (...) {
            }
            refreshing_ = false;
        });
    } catch (const std::exception& error) {
        // Out of threads (or memory): the stored copy stays in force, and
        // the next lookup tries again.
        refreshing_ = false;
        common::DefaultLogger().warn("{}: catalog refresh not started: {}", kPluginName,
                                     error.what());
    }
}

bool ModelsDevCatalog::Refresh(bool only_if_missing, const lifetime::PendingTask* task) const {
    const auto stop = [this, task] {
        return stopping_.load() || (task != nullptr && task->cancel_requested());
    };
    std::lock_guard<std::mutex> fetch_lock(fetch_mutex_);
    if (stop()) return false;
    if (only_if_missing) {
        // Another lookup's download finished (or failed) while this one
        // waited for the lock: its outcome stands.
        std::lock_guard<std::mutex> lock(mutex_);
        if (index_) return true;
        if (failed_at_.has_value() && now_() - *failed_at_ < kRetryAfterFailure.count()) {
            return false;
        }
    }

    // Revalidate the held copy rather than download it again: models.dev
    // answers an unchanged catalog with a 304 and no body.
    std::shared_ptr<const ModelsDevIndex> held;
    net::HttpValidators stored;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        held = index_;
        if (held) stored = validators_;
    }
    std::shared_ptr<const ModelsDevIndex> fresh;
    net::HttpValidators validators;
    bool unchanged = false;
    std::string error;
    try {
        Fetched fetched = fetch_(stored, stop);
        validators = std::move(fetched.validators);
        if (fetched.not_modified && held) {
            unchanged = true;
            fresh = held;  // no parse: the held index is the document's
        } else {
            if (!llm::JsonDepthWithinLimit(fetched.body)) {
                throw std::runtime_error("nested too deeply");
            }
            auto index = ModelsDevIndex::FromModelsDev(json::parse(fetched.body));
            if (index.ModelCount() == 0) throw std::runtime_error("the document lists no models");
            fresh = std::make_shared<const ModelsDevIndex>(std::move(index));
        }
    } catch (const std::exception& failure) {
        error = failure.what();
    }
    // A 304 that names no validators keeps the ones it answered to.
    if (unchanged && validators.empty()) validators = stored;
    const std::int64_t now = now_();

    // Shut down (or cancelled) while downloading: neither stored nor
    // published.
    if (stop()) return false;
    if (!fresh) {
        std::lock_guard<std::mutex> lock(mutex_);
        failed_at_ = now;
        if (failure_logged_) return false;
        failure_logged_ = true;
        common::DefaultLogger().warn(
            "{}: downloading the models.dev catalog failed ({}); {}", kPluginName, error,
            index_ ? "answering from the stored copy"
                   : "no model metadata from it until a download succeeds");
        return false;
    }

    // Stored before it is published, serialized by fetch_mutex_: a store
    // failure costs only the next server run its copy.
    if (storage_ != nullptr) {
        try {
            json record = fresh->ToStored();
            record["fetched_at"] = now;
            record["etag"] = validators.etag;
            record["last_modified"] = validators.last_modified;
            storage_->Set(kPluginName, kStorageKey, record.dump());
        } catch (const std::exception& failure) {
            common::DefaultLogger().warn("{}: storing the models.dev catalog failed: {}",
                                         kPluginName, failure.what());
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    index_ = fresh;
    fetched_at_ = now;  // a revalidation restarts the refresh interval too
    validators_ = std::move(validators);
    failed_at_.reset();
    failure_logged_ = false;
    if (unchanged) {
        common::DefaultLogger().info("{}: models.dev catalog unchanged; keeping the stored copy",
                                     kPluginName);
    } else {
        common::DefaultLogger().info("{}: models.dev catalog downloaded: {} models of {} providers",
                                     kPluginName, fresh->ModelCount(), fresh->TableCount());
    }
    return true;
}

void ModelsDevCatalog::NoteOnce(const std::string& note) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!noted_.insert(note).second) return;
    }
    common::DefaultLogger().warn("{}: {}", kPluginName, note);
}

}  // namespace minimal::metadata_modelsdev
