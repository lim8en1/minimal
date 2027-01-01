#include "modelsdev_catalog.hpp"

#include <limits>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/atomic_write.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/net/body_pipe.hpp"
#include "minimal/net/http_client.hpp"
#include "policy.hpp"

namespace minimal::metadata_modelsdev {

using nlohmann::json;

Fetcher HttpFetcher(std::chrono::milliseconds timeout) {
    return [timeout](const net::HttpValidators& stored, const std::function<bool()>& stop,
                     const net::HttpBodyChunkSink& body) {
        net::HttpRequest request;
        request.url = kCatalogUrl;
        request.request_timeout = timeout;
        // Counted decoded: the document arrives compressed (~0.9 MB of gzip
        // for ~7.5 MB of JSON) and must still fit the bound once inflated.
        request.max_response_bytes = kMaxCatalogBytes;
        request.should_abort = stop;
        // models.dev sends an ETag: an unchanged catalog costs a 304.
        request.validators = stored;
        const net::HttpResponse response = net::HttpClient{}.StreamGet(request, body);
        Fetched fetched;
        fetched.validators = response.validators();
        if (response.not_modified() && !stored.empty()) {
            fetched.not_modified = true;
            return fetched;
        }
        if (!common::IsSuccessStatus(response.status)) {
            throw std::runtime_error("HTTP " + std::to_string(response.status));
        }
        return fetched;
    };
}

std::int64_t SystemNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

namespace {

// A stored validator goes back to models.dev as a request header, which the
// transport refuses with a control character in it -- every refresh would
// fail. A damaged one is dropped instead: the next download is unconditional.
std::string StoredValidator(const json& stored, const char* key) {
    const auto it = stored.find(key);
    if (it == stored.end() || !it->is_string()) return {};
    std::string value = it->get<std::string>();
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7f) return {};  // NOLINT(readability-magic-numbers) -- C0 and DEL
    }
    return value;
}

}  // namespace

ModelsDevCatalog::ModelsDevCatalog(Settings settings, std::filesystem::path store_file,
                                   Fetcher fetch, Clock now, lifetime::PendingTaskService* tasks)
    : settings_(settings),
      store_file_(std::move(store_file)),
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
    // sees stopping_ before it starts. Nothing touches the stored copy
    // after this.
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

bool ModelsDevCatalog::BackingOffLocked(std::int64_t now) const {
    // A failure "in the future" (the clock stepped back since) backs off
    // nothing: waiting for the clock to catch up could be any length.
    return failed_at_.has_value() && now >= *failed_at_ &&
           now - *failed_at_ < kRetryAfterFailure.count();
}

std::shared_ptr<const ModelsDevIndex> ModelsDevCatalog::Current() const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // After Shutdown nothing is loaded: the server is going away.
        if (!loaded_ && !stopping_) {
            loaded_ = true;
            LoadStoredLocked();
        }
        const std::int64_t now = now_();
        const bool backing_off = BackingOffLocked(now);
        if (index_) {
            // A clock stepped back reads as stale, not as fresh until it
            // catches up.
            const std::int64_t age =
                now < fetched_at_ ? std::numeric_limits<std::int64_t>::max() : now - fetched_at_;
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
    // A pending task while it does: a lookup's thread may be one the exit
    // joins before the plugins shut down (a discovery refresh filling its
    // listing), and the cancel then stops the download -- Shutdown's
    // stopping_ would come only after that join waited out fetch_timeout.
    std::unique_ptr<lifetime::PendingTask> task;
    if (tasks_ != nullptr) {
        task = tasks_->Begin(std::string(kPluginName) + ": catalog download",
                             lifetime::PendingTaskKind::kModelMetadata);
    }
    (void)Refresh(/*only_if_missing=*/true, task.get());
    std::lock_guard<std::mutex> lock(mutex_);
    return index_;
}

void ModelsDevCatalog::LoadStoredLocked() const {
    if (store_file_.empty()) return;
    try {
        const auto raw = common::ReadFile(store_file_, kMaxStoredCatalogBytes);
        if (raw.status == common::ReadFileResult::Status::kNotFound) return;
        if (!raw.ok()) throw std::runtime_error(raw.error);
        if (!llm::JsonDepthWithinLimit(raw.contents)) throw std::runtime_error("nested too deeply");
        json stored;
        auto index = std::make_shared<const ModelsDevIndex>(
            ModelsDevIndex::ParseStored(raw.contents, stored));
        if (index->ModelCount() == 0) throw std::runtime_error("it lists no models");
        const auto at = stored.find("fetched_at");
        // No timestamp reads as ancient: the copy is used and refreshed. So
        // does one in the future (a clock set back, a damaged file), which
        // would otherwise keep the copy "fresh" -- never refreshed -- until
        // the clock caught up.
        fetched_at_ = at != stored.end() && at->is_number_integer() ? at->get<std::int64_t>() : 0;
        // A negative one likewise: near INT64_MIN, now - fetched_at_
        // overflowed and the copy could read as fresh for good.
        if (fetched_at_ > now_() || fetched_at_ < 0) fetched_at_ = 0;
        validators_.etag = StoredValidator(stored, "etag");
        validators_.last_modified = StoredValidator(stored, "last_modified");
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
        if (tasks_ != nullptr) {
            task = tasks_->Begin(std::string(kPluginName) + ": catalog refresh",
                                 lifetime::PendingTaskKind::kModelMetadata);
        }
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
        // the next try waits the failure back-off -- not the next lookup,
        // which would warn once per lookup while the copy is stale.
        refreshing_ = false;
        failed_at_ = now_();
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
        if (BackingOffLocked(now_())) return false;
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
        // Translated as it arrives: the document's megabytes are never held
        // whole, as text or as a DOM.
        ModelsDevIndex index;
        net::BodyPipe pipe([&index](net::BodyPipe::Iterator first, net::BodyPipe::Iterator last) {
            index = ModelsDevIndex::ParseModelsDev(first, last);
        });
        Fetched fetched = fetch_(stored, stop, [&pipe](std::string_view chunk) {
            pipe.Feed(chunk);
            return true;
        });
        validators = std::move(fetched.validators);
        if (fetched.not_modified && held) {
            unchanged = true;
            fresh = held;  // no parse: the held index is the document's
        } else {
            pipe.Finish();
            if (index.ModelCount() == 0) throw std::runtime_error("the document lists no models");
            fresh = std::make_shared<const ModelsDevIndex>(std::move(index));
        }
    } catch (const std::exception& failure) {
        error = failure.what();
    }
    // A 304 updates the validators it names and keeps the others it
    // answered to.
    if (unchanged) {
        net::HttpValidators kept = stored;
        kept.Update(validators);
        validators = std::move(kept);
    }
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
    // failure costs only the next server run its copy. A file of its own in
    // the plugin's data dir, not a PluginStorage value: the translated index
    // is past that store's per-value quota (~1.3 MB, Dec 2026), and it is
    // one document written whole, which an atomic file write is.
    if (!store_file_.empty()) {
        try {
            const json header{{"fetched_at", now},
                              {"etag", validators.etag},
                              {"last_modified", validators.last_modified}};
            // Owner-only, like everything else in the data dir.
            const auto written =
                common::write_owner_only_file(store_file_, fresh->ToStored(header));
            if (!written.ok) throw std::runtime_error(written.error);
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
