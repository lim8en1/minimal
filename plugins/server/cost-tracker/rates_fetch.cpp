#include "rates_fetch.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/net/body_pipe.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/common/http_status.hpp"

namespace minimal::cost_tracker {
namespace {

std::string Iso8601UtcNow() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    gmtime_r(&time, &utc);
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return out.str();
}

// One source: HTTP GET (with its bearer, when configured), parse, ingest. On
// ANY failure returns an empty map and fills `error` -- never throws, never
// touches storage.
std::map<std::string, Rate> FetchSource(const RateSourceSettings& source, int timeout_ms,
                                        std::string& error, const std::function<bool()>& stop) {
    const std::string& label = source.name;
    net::HttpRequest request;
    request.url = source.url;
    request.request_timeout = std::chrono::milliseconds(timeout_ms);
    request.should_abort = stop;
    if (source.api_key.configured()) {
        try {
            request.headers.push_back({"Authorization", "Bearer " + source.api_key.Get().value});
        } catch (const std::exception& err) {
            error = label + " api key: " + err.what();
            return {};
        }
    }
    // A catalog runs to megabytes, and its DOM to several times that:
    // ingested as it arrives, never held whole as text or DOM. A parse that
    // fails ends the download with its own error.
    std::map<std::string, Rate> rates;
    net::BodyPipe pipe([&rates, format = source.format](net::BodyPipe::Iterator first,
                                                         net::BodyPipe::Iterator last) {
        rates = ParsePrices(format, first, last);
    });
    try {
        const net::HttpResponse response =
            net::HttpClient{}.StreamGet(request, [&pipe](std::string_view chunk) {
                pipe.Feed(chunk);
                return true;
            });
        if (!common::IsSuccessStatus(response.status)) {
            error = label + " fetch failed: HTTP " + std::to_string(response.status);
            return {};
        }
        pipe.Finish();
    } catch (const net::HttpError& err) {
        error = label + " fetch failed: " + err.what();
        return {};
    } catch (const nlohmann::json::exception& err) {
        error = label + " snapshot is not valid JSON: " + err.what();
        return {};
    } catch (const std::exception& err) {
        error = label + " snapshot could not be read: " + err.what();
        return {};
    }
    if (rates.empty()) {
        error = "the " + label + " snapshot contained no per-token-priced models (is it " +
                RateFormatName(source.format) + "-shaped?)";
    }
    return rates;
}

// A source's failure, in words when there is memory for them: called from
// the noexcept worker's handlers, where an allocation failing in turn must
// not escape (std::terminate). Then the source fails unexplained.
void FetchFailed(SourceFetchOutcome& result, const std::string& name, const char* what) noexcept {
    try {
        result.error = name + " fetch failed";
        if (what != nullptr) result.error += std::string(": ") + what;
    } catch (...) {
        result.error.clear();
    }
}

// Unix seconds for the same kind of instant -- the snapshot's machine-usable
// timestamp, the one the startup staleness gate reads (the ISO string above is
// diagnostic only).
std::int64_t UnixSecondsNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

RatesFetchOutcome FetchAndUpdateRates(const CostSettings& settings, CostStore& store,
                                      RateTable& rates, std::function<bool()> stop) {
    RatesFetchOutcome outcome;
    const auto& sources = settings.rate_sources;
    if (sources.empty()) {
        outcome.error = "no rate_sources configured";
        return outcome;
    }

    // Nothing could be kept: answering "updated" for prices that were never
    // stored -- and that RefreshFetched then drops -- would be a lie.
    if (!store.available()) {
        outcome.error = "rates cannot be cached: the host does not provide plugin storage";
        return outcome;
    }

    outcome.fetched_at = Iso8601UtcNow();
    const std::int64_t fetched_at_unix = UnixSecondsNow();
    // Fetched CONCURRENTLY, not sequentially: each is an independent
    // blocking HTTP GET (own socket, own net::HttpClient instance -- no
    // shared state between the calls), so running them one after the other
    // would sum worst-case latency for no reason. This matters most on the
    // paths that block a human or the whole process on the result: startup
    // auto-refresh and the `.rpc refresh_rates` handler thread (`minimal
    // plugin call cost-tracker refresh_rates`) both run through here.
    //
    // Each source is cached the moment it is fetched, and its prices freed:
    // a catalog's map is megabytes, and holding every source's until the
    // last one answered only added them up. Each cache write is its own
    // step: whichever snapshot persists takes effect regardless of what
    // happens to the others -- one shared try once meant a written snapshot
    // never reached the live RateTable because a LATER write threw before
    // RefreshFetched() ran.
    outcome.sources.resize(sources.size());
    {
        std::vector<std::thread> workers;
        workers.reserve(sources.size());
        // Never throws: a worker is a std::thread, and an escaping exception
        // (an allocation failure on a multi-MB catalog) would std::terminate
        // the server. Each result slot is its own source's.
        const auto fetch = [&](std::size_t i) noexcept {
            auto& result = outcome.sources[i];
            // The source's own name, not the result's copy: that copy may be
            // the allocation that failed and sent the fetch inline, and a
            // snapshot cached under "" would be no source's.
            const std::string& name = sources[i].name;
            try {
                std::map<std::string, Rate> fetched = FetchSource(
                    sources[i], settings.rates_fetch_timeout_ms, result.error, stop);
                if (fetched.empty()) return;
                try {
                    FetchedRates snapshot;
                    snapshot.fetched_at = outcome.fetched_at;
                    snapshot.fetched_at_unix = fetched_at_unix;
                    const int count = static_cast<int>(fetched.size());
                    snapshot.models = std::move(fetched);
                    store.SetFetchedRates(name, snapshot);
                    result.updated = count;
                } catch (const std::exception& err) {
                    // Inside the outer try: should these words fail to
                    // allocate, its handlers below take the throw.
                    result.error = "caching the " + name + " rates failed: " + err.what();
                }
            } catch (const std::exception& err) {
                FetchFailed(result, name, err.what());
            } catch (...) {
                FetchFailed(result, name, nullptr);
            }
        };
        for (std::size_t i = 0; i < sources.size(); ++i) {
            // A thread that cannot be started (EAGAIN under a thread limit,
            // or no memory for its state) fetches inline instead: unwinding
            // past the joinable workers already started would std::terminate
            // the server. The name's copy allocates too, so it is inside.
            try {
                outcome.sources[i].name = sources[i].name;
                workers.emplace_back(fetch, i);
            } catch (...) {
                fetch(i);
            }
        }
        for (auto& worker : workers) worker.join();
    }
    for (const auto& result : outcome.sources) outcome.updated += result.updated;

    const bool any_stored = outcome.updated > 0;
    if (any_stored) rates.RefreshFetched();
    outcome.ok = any_stored;
    // A degraded success: each fresh tier takes effect while the failed ones
    // stay stale -- the same rule a total failure obeys, just per source.
    // Fetch errors and store errors are both reported here.
    std::string notes;
    for (const auto& result : outcome.sources) {
        if (result.error.empty()) continue;
        notes += notes.empty() ? result.error : "; " + result.error;
    }
    if (!any_stored) {
        outcome.fetched_at.clear();
        outcome.error = notes;
    } else if (!notes.empty()) {
        outcome.warning = notes;
    }
    return outcome;
}

}  // namespace minimal::cost_tracker
