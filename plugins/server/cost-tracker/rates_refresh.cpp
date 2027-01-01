#include "rates_refresh.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>

#include "minimal/common/logger.hpp"
#include "rates_fetch.hpp"

namespace minimal::cost_tracker {

bool RefreshRatesDue(const std::vector<std::optional<FetchedRates>>& snapshots,
                     const CostSettings& settings) {
    if (snapshots.empty()) return false;  // no sources: nothing to fetch
    if (settings.rates_refresh_days <= 0) return true;  // 0: fetch on every start
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    // Absent snapshot or a zero timestamp: no cache, or a cache written by a
    // build before fetched_at_unix existed -- both fetch.
    const auto stale = [now, horizon = std::chrono::seconds(std::chrono::days(settings.rates_refresh_days)).count()](
                           const std::optional<FetchedRates>& rates) {
        return !rates || rates->fetched_at_unix <= 0 || now - rates->fetched_at_unix >= horizon;
    };
    return std::any_of(snapshots.begin(), snapshots.end(), stale);
}

void RatesRefresher::MaybeStart() {
    // Storage is the fetch's cache; without the seam there is nothing to
    // refresh (bundled/config tiers still price every report). Said, like
    // every skip: a refresh that never ran must not read like one that did.
    if (storage_ == nullptr) {
        common::DefaultLogger().info(
            "cost-tracker: no plugin storage to cache pricing snapshots in; not refreshing at "
            "startup");
        return;
    }
    // A source removed or renamed since the last start: its snapshot prices
    // nothing any more (RateTable reads only configured names), so it goes.
    std::vector<std::string> configured;
    for (const auto& source : settings_.rate_sources) configured.push_back(source.name);
    try {
        if (const auto removed = store_.PruneFetchedRates(configured); !removed.empty()) {
            std::string names;
            for (const auto& name : removed) names += (names.empty() ? "" : ", ") + name;
            common::DefaultLogger().info(
                "cost-tracker: dropped the cached prices of {} -- no longer in rate_sources", names);
        }
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("cost-tracker: pruning cached prices failed: {}", error.what());
    }
    // The headers registration's RefreshFetched already parsed, when the
    // table's tiers are these sources; otherwise read here. A snapshot that
    // cannot be read counts as absent: the gate errs toward fetching.
    std::vector<std::optional<FetchedRates>> snapshots;
    if (auto headers = rates_.FetchedHeaders(configured)) {
        snapshots = std::move(*headers);
    } else {
        for (const auto& source : settings_.rate_sources) {
            try {
                snapshots.push_back(store_.GetFetchedRates(source.name));
            } catch (const std::exception& error) {
                common::DefaultLogger().warn(
                    "cost-tracker: reading the cached {} prices failed: {}", source.name,
                    error.what());
                snapshots.emplace_back();
            }
        }
    }
    if (settings_.rate_sources.empty()) {
        common::DefaultLogger().info(
            "cost-tracker: no rate_sources configured; not refreshing at startup");
        return;
    }
    if (!RefreshRatesDue(snapshots, settings_)) {
        // Said, not silent: a skipped refresh must not read like one that
        // never ran. The oldest snapshot is what the next fetch waits on;
        // every snapshot is present here (an absent one is due).
        const auto oldest = std::min_element(
            snapshots.begin(), snapshots.end(), [](const auto& a, const auto& b) {
                return a && b && a->fetched_at_unix < b->fetched_at_unix;
            });
        if (oldest != snapshots.end() && *oldest) {
            common::DefaultLogger().info(
                "cost-tracker: pricing snapshots are fresh (oldest fetched {}, refreshed every "
                "{} day(s)); not refreshing at startup",
                (*oldest)->fetched_at, settings_.rates_refresh_days);
        }
        return;
    }
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) return;
    try {
        // Begun here, on the registration thread, so the server is held from
        // before it listens; the worker drops it when the fetch is over.
        std::shared_ptr<lifetime::PendingTask> task;
        if (tasks_ != nullptr) {
            task = tasks_->Begin("cost-tracker: rates refresh",
                                 lifetime::PendingTaskKind::kModelMetadata);
        }
        worker_ = std::thread([this, task = std::move(task)] { Run(task.get()); });
    } catch (const std::exception& error) {
        // Out of threads (or memory): the refresh is a convenience, never a
        // reason the plugin fails to register. The prices stay as cached.
        started_ = false;
        common::DefaultLogger().warn("cost-tracker: startup rates refresh not started: {}",
                                     error.what());
    }
}

void RatesRefresher::Run(const lifetime::PendingTask* task) {
    const auto stopping = [this, task] {
        return stopping_.load() || (task != nullptr && task->cancel_requested());
    };
    // The fetch carries its own degrade rules: per-source independence, the
    // previous snapshot staying in force on failure. A failed refresh is a
    // log line, never an error surfaced anywhere -- the auto path has no
    // caller to answer.
    // Nothing may escape a thread body (std::terminate takes the server
    // down): a storage or allocation failure is the same log line as a
    // failed download.
    // The report below is inside the guard too: its formatting allocates.
    try {
        RatesFetchOutcome outcome;
        try {
            outcome = FetchAndUpdateRates(settings_, store_, rates_, stopping);
        } catch (const std::exception& error) {
            outcome = RatesFetchOutcome{};
            outcome.error = error.what();
        }
        if (stopping()) return;   // shutting down: nothing to report
        Report(outcome);
    } catch (...) {
        // Nothing left to tell it with: the refresh's own outcome stands.
    }
}

void RatesRefresher::Report(const RatesFetchOutcome& outcome) {
    if (outcome.ok) {
        std::string per_source;
        for (const auto& source : outcome.sources) {
            per_source += (per_source.empty() ? "" : ", ") + source.name + " " +
                          std::to_string(source.updated);
        }
        common::DefaultLogger().info("cost-tracker: refreshed {} model rate(s) at startup "
                                     "({}, snapshot of {}){}",
                                     outcome.updated, per_source, outcome.fetched_at,
                                     outcome.warning.empty() ? "" : "; " + outcome.warning);
    } else {
        common::DefaultLogger().warn("cost-tracker: startup rates refresh failed; keeping the "
                                     "previous prices: {}",
                                     outcome.error);
    }
}

void RatesRefresher::Shutdown() {
    // The download is abandoned, not waited out: a server that failed its
    // startup (or was stopped) exited only once a slow rates server answered.
    stopping_ = true;
    if (worker_.joinable()) worker_.join();
}

}  // namespace minimal::cost_tracker
