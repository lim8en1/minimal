// cost-tracker's stored history layout (cost_store.hpp "SHAPE"): a head per
// session and sealed chunks, every value bounded. One value per session froze
// a long session's history at PluginStorage's per-value cap.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include "cost_observer.hpp"
#include "cost_store.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/plugins/policy.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "spend.hpp"

#include "../plugins/server/cost-tracker/fair_shared_mutex.hpp"
#include "../plugins/server/cost-tracker/in_flight.hpp"
#include "../plugins/server/cost-tracker/policy.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;
using namespace std::chrono;

namespace {

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    RateTable rates{[] {
                        RateSources sources;
                        sources.config_rates = nlohmann::json::parse(
                            R"({"m1": {"input": 2.0, "output": 8.0}})");
                        return sources;
                    }(),
                    &storage};
};

std::int64_t Utc(int y, unsigned m, unsigned d, int h = 0) {
    const sys_seconds at = sys_days{year{y} / month{m} / day{d}} + hours{h};
    return duration_cast<milliseconds>(at.time_since_epoch()).count();
}

TurnRecord TurnAt(std::int64_t at, const std::string& model, std::int64_t in,
                  std::int64_t first_seq = -1, std::int64_t last_seq = -1) {
    TurnRecord turn;
    turn.model = model;
    turn.at_unix_ms = at;
    turn.usage = UsageRecord{in, 0, 0, 0, true};
    turn.first_seq = first_seq;
    turn.last_seq = last_seq;
    return turn;
}

// $1 per million input tokens, whatever the model: totals in whole dollars.
const RateResolver kDollarPerMtok = [](const PricedProvider&, const std::string&) {
    Rate rate;
    rate.input_per_mtok = 1.0;
    return std::optional<Rate>(rate);
};

nlohmann::json Head(Harness& harness, const std::string& session_id) {
    const auto head = harness.storage.Get(kStorageNamespace, kSessionKeyPrefix + session_id);
    REQUIRE(head);
    return nlohmann::json::parse(*head);
}

// Every value the plugin stores for its histories, and their sizes.
std::vector<std::size_t> HistoryValueSizes(Harness& harness) {
    std::vector<std::size_t> sizes;
    for (const char* prefix : {kSessionKeyPrefix, kHistoryChunkKeyPrefix}) {
        for (const auto& key : harness.storage.Keys(kStorageNamespace, prefix)) {
            sizes.push_back(harness.storage.Get(kStorageNamespace, key)->size());
        }
    }
    return sizes;
}

// A legacy turn's "at": fixed width, so every turn is the same size.
constexpr std::int64_t kLegacyAt = 1'000'000;

// A history as the store wrote it before chunks: every turn in one value.
std::string LegacyBlob(std::size_t turns, const std::string& model) {
    nlohmann::json blob = {{"parent_session_id", "lead"}, {"project_root", "/work/repo"}};
    blob["turns"] = nlohmann::json::array();
    for (std::size_t i = 0; i < turns; ++i) {
        blob["turns"].push_back({{"model", model},
                                 {"at", kLegacyAt + static_cast<std::int64_t>(i)},
                                 {"in", 1'000'000},
                                 {"out", 0},
                                 {"reported", true}});
    }
    return blob.dump();
}

}  // namespace

TEST_CASE("a history past one value's cap keeps appending, and its totals stay right",
          "[cost_tracker][storage][regression]") {
    // One value per session: past PluginStorage's cap every append threw (the
    // observer logged it), the history froze and a budget undercounted.
    Harness harness;
    const std::string model(2000, 'm');  // ~2 KiB a turn: the cap in a few hundred
    std::size_t turns = 0;
    std::size_t stored_bytes = 0;
    while (stored_bytes <= 2 * plugins::kMaxPluginStorageValueBytes) {
        harness.store.AppendTurn("s1", "lead", "/work/repo",
                                 TurnAt(static_cast<std::int64_t>(turns), model, 1'000'000));
        ++turns;
        stored_bytes += model.size();
    }

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == turns);
    for (std::size_t i = 0; i < turns; ++i) {
        REQUIRE(history.turns[i].at_unix_ms == static_cast<std::int64_t>(i));  // in order
    }
    CHECK(history.parent_session_id == "lead");
    CHECK(history.project_root == "/work/repo");
    const auto totals = Aggregate("s1", "", history.turns, kDollarPerMtok);
    CHECK(totals.total_turns == static_cast<int>(turns));
    CHECK(totals.total_cost == static_cast<double>(turns));

    // Bounded per value: no value past the chunk size by more than a turn.
    std::size_t total = 0;
    for (const auto size : HistoryValueSizes(harness)) {
        CHECK(size <= kHistoryChunkBytes + model.size() + 256);
        total += size;
    }
    CHECK(total > plugins::kMaxPluginStorageValueBytes);
    const auto head = Head(harness, "s1");
    CHECK(head["chunks"].get<std::int64_t>() > 1);
    // Every chunk stored is one the head counts: none orphaned by a seal.
    CHECK(harness.storage.Keys(kStorageNamespace, std::string(kHistoryChunkKeyPrefix) + "s1/")
              .size() == head["chunks"].get<std::size_t>());

    // The fields alone, for the session index: the head, no turns.
    const auto fields = harness.store.LoadFields("s1");
    CHECK(fields.parent_session_id == "lead");
    CHECK(fields.project_root == "/work/repo");
    CHECK(fields.turns.empty());
}

TEST_CASE("an old single-value history reads as is and is sealed into chunks by its next append",
          "[cost_tracker][storage][regression]") {
    Harness harness;
    // Just under the old cap: the frozen state, where the next append threw.
    const std::string model(500, 'm');
    const std::size_t per_turn = LegacyBlob(2, model).size() - LegacyBlob(1, model).size();
    const std::size_t turns =
        (plugins::kMaxPluginStorageValueBytes - LegacyBlob(0, model).size()) / per_turn;
    REQUIRE(LegacyBlob(turns, model).size() <= plugins::kMaxPluginStorageValueBytes);
    REQUIRE(LegacyBlob(turns + 1, model).size() > plugins::kMaxPluginStorageValueBytes);
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "old",
                        LegacyBlob(turns, model));
    REQUIRE(harness.store.Load("old").turns.size() == turns);

    harness.store.AppendTurn("old", "", "",
                             TurnAt(kLegacyAt + static_cast<std::int64_t>(turns), "m1", 1));

    const auto history = harness.store.Load("old");
    REQUIRE(history.turns.size() == turns + 1);
    for (std::size_t i = 0; i <= turns; ++i) {
        REQUIRE(history.turns[i].at_unix_ms == kLegacyAt + static_cast<std::int64_t>(i));
    }
    CHECK(history.turns.back().model == "m1");
    CHECK(history.parent_session_id == "lead");  // pinned fields survive the seal
    CHECK(history.project_root == "/work/repo");

    const auto head = Head(harness, "old");
    CHECK(head["chunks"].get<std::int64_t>() > 1);
    CHECK(head["turns"].size() == 1);  // the tail holds only the new turn
    for (const auto size : HistoryValueSizes(harness)) {
        CHECK(size <= kHistoryChunkBytes + model.size() + 256);
    }
}

TEST_CASE("the spend periods sum a session whose turns span its chunks",
          "[cost_tracker][storage][spend]") {
    Harness harness;
    // Three days of turns every hour, stored across several chunks whose
    // boundaries fall inside the day and hour buckets.
    SessionHistory saved;
    std::int64_t turn_count = 0;
    for (unsigned day = 16; day <= 18; ++day) {
        for (int hour = 0; hour < 24; ++hour) {
            for (int i = 0; i < 40; ++i) {
                saved.turns.push_back(TurnAt(Utc(2026, 12, day, hour), "m1", 500'000));
                ++turn_count;
            }
        }
    }
    harness.store.Save("s1", saved);
    REQUIRE(Head(harness, "s1")["chunks"].get<std::int64_t>() >= 3);  // ~5 sealed
    REQUIRE(harness.store.Load("s1").turns.size() == static_cast<std::size_t>(turn_count));

    const std::int64_t now = Utc(2026, 12, 18, 23);
    const SpendClock clock{[now] { return now; }, FixedUtcOffset(seconds{0})};
    const auto days = BuildSpendReport(harness.store, harness.rates, SpendPeriod::kDay, 3, clock);
    REQUIRE(days.buckets.size() == 3);
    for (const auto& bucket : days.buckets) {
        CHECK(bucket.totals.total_turns == 24 * 40);
        CHECK(bucket.totals.total_cost == 24 * 40 * 1.0);  // $2/Mtok, half a million
    }
    const auto hours = BuildSpendReport(harness.store, harness.rates, SpendPeriod::kHour, 48, clock);
    REQUIRE(hours.buckets.size() == 48);
    for (const auto& bucket : hours.buckets) CHECK(bucket.totals.total_turns == 40);
    CHECK(hours.window.total_turns == 48 * 40);
}

TEST_CASE("a rewind across chunks rewrites the history and leaves no old chunk behind",
          "[cost_tracker][storage]") {
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    SessionHistory saved;
    saved.parent_session_id = "lead";
    for (std::int64_t seq = 0; seq < 3000; ++seq) saved.turns.push_back(TurnAt(seq, "m1", 1, seq, seq));
    harness.store.Save("s1", saved);
    const auto before = Head(harness, "s1");
    REQUIRE(before["chunks"].get<std::int64_t>() > 2);

    agent::SessionInfo info;
    info.session_id = "s1";
    observer.OnSessionRewound(info, 1000);  // the cut lands in an early chunk

    const auto history = harness.store.Load("s1");
    REQUIRE(history.turns.size() == 1000);
    CHECK(history.turns.back().last_seq == 999);
    CHECK(history.parent_session_id == "lead");
    const auto after = Head(harness, "s1");
    CHECK(after["chunk_gen"].get<std::int64_t>() == before["chunk_gen"].get<std::int64_t>() + 1);
    // Only the new generation's chunks remain.
    const auto keys =
        harness.storage.Keys(kStorageNamespace, std::string(kHistoryChunkKeyPrefix) + "s1/");
    CHECK(keys.size() == after["chunks"].get<std::size_t>());
    for (const auto& key : keys) {
        CHECK(key.rfind(std::string(kHistoryChunkKeyPrefix) + "s1/" +
                            std::to_string(after["chunk_gen"].get<std::int64_t>()) + "/",
                        0) == 0);
    }
}

TEST_CASE("a deleted session's chunked history stays: it is the spend record",
          "[cost_tracker][storage]") {
    Harness harness;
    CostSessionObserver observer(harness.store, harness.in_flight);
    SessionHistory saved;
    for (std::int64_t i = 0; i < 2000; ++i) saved.turns.push_back(TurnAt(i, "m1", 1));
    harness.store.Save("s1", saved);
    agent::SessionInfo info;
    info.session_id = "s1";
    agent::RoundUsage round;
    round.model = "m1";
    round.usage = llm::Usage{1000, 10, 0, 0};
    round.turn = 1;
    observer.OnProviderRound(info, round);
    const auto keys_before = harness.storage.Keys(kStorageNamespace);

    observer.OnSessionDeleted("s1");

    CHECK(harness.in_flight.Records("s1").empty());
    CHECK(harness.storage.Keys(kStorageNamespace) == keys_before);
    CHECK(harness.store.Load("s1").turns.size() == 2000);
}

TEST_CASE("a head naming a chunk that is not there, or a malformed count, is corruption",
          "[cost_tracker][storage][invariant]") {
    Harness harness;
    SessionHistory saved;
    for (std::int64_t i = 0; i < 2000; ++i) saved.turns.push_back(TurnAt(i, "m1", 1));
    harness.store.Save("s1", saved);
    const auto gen = Head(harness, "s1")["chunk_gen"].get<std::int64_t>();
    REQUIRE(harness.storage.Delete(kStorageNamespace, std::string(kHistoryChunkKeyPrefix) +
                                                          "s1/" + std::to_string(gen) + "/1"));
    CHECK_THROWS_WITH(harness.store.Load("s1"), Catch::Matchers::ContainsSubstring("chunk 1"));

    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s2",
                        R"({"chunks": -1, "turns": []})");
    CHECK_THROWS_WITH(harness.store.Load("s2"), Catch::Matchers::ContainsSubstring("\"chunks\""));
    CHECK_THROWS(harness.store.AppendTurn("s2", "", "", TurnAt(0, "m1", 1)));
    CHECK(harness.storage.Get(kStorageNamespace, std::string(kSessionKeyPrefix) + "s2") ==
          std::optional<std::string>(R"({"chunks": -1, "turns": []})"));
}

TEST_CASE("a Save over a head it cannot read throws and writes nothing",
          "[cost_tracker][storage][invariant]") {
    // Guessing the stored generation would write the new chunks over the
    // ones the stored head counts, before the new head commits.
    Harness harness;
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1", "{nope");
    SessionHistory saved;
    for (std::int64_t i = 0; i < 2000; ++i) saved.turns.push_back(TurnAt(i, "m1", 1));
    CHECK_THROWS_AS(harness.store.Save("s1", saved), std::runtime_error);
    CHECK(harness.storage.Get(kStorageNamespace, std::string(kSessionKeyPrefix) + "s1") ==
          std::optional<std::string>("{nope"));
    CHECK(harness.storage.Keys(kStorageNamespace, kHistoryChunkKeyPrefix).empty());
}

TEST_CASE("a read racing a rewrite sees one whole history, never a missing chunk",
          "[cost_tracker][storage]") {
    // A Save replaces the chunks under a new generation and deletes the old
    // ones: a reader between the head and its chunks must not find them gone,
    // nor read one history's head with the other's chunks.
    Harness harness;
    SessionHistory small;
    SessionHistory large;
    for (std::int64_t i = 0; i < 1500; ++i) small.turns.push_back(TurnAt(i, "small", 1));
    for (std::int64_t i = 0; i < 3000; ++i) large.turns.push_back(TurnAt(i, "large", 1));
    harness.store.Save("s1", small);

    // The reader reads without pause, so every Save contends with a read
    // (no hook pins where in the Save it lands: 50 Saves vary it); the
    // writer waits for a read to finish before its next Save, which keeps
    // this test about torn reads, not about the lock's order (the
    // FairSharedMutex tests below cover that).
    constexpr int kSaves = 50;
    std::mutex mu;
    std::condition_variable cv;
    int reads = 0;  // guarded by mu
    std::atomic<bool> writer_done{false};
    std::atomic<int> writer_failures{0};
    std::thread writer([&] {
        int reads_seen = 0;
        for (int i = 0; i < kSaves; ++i) {
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [&] { return reads > reads_seen; });
                reads_seen = reads;
            }
            try {
                harness.store.Save("s1", i % 2 == 0 ? large : small);
            } catch (const std::exception&) {
                writer_failures.fetch_add(1);
            }
        }
        writer_done.store(true);
    });
    int torn = 0;
    int failed = 0;
    while (!writer_done.load()) {
        try {
            const auto turns = harness.store.Load("s1").turns;
            // Never empty: a history is stored before the writer starts.
            const auto is_whole = [&](const SessionHistory& one) {
                return turns.size() == one.turns.size() &&
                       std::all_of(turns.begin(), turns.end(), [&](const TurnRecord& t) {
                           return t.model == one.turns.front().model;
                       });
            };
            if (!is_whole(small) && !is_whole(large)) ++torn;
        } catch (const std::exception&) {
            ++failed;
        }
        {
            const std::lock_guard<std::mutex> lock(mu);
            ++reads;
        }
        cv.notify_one();
    }
    writer.join();
    CHECK(reads >= kSaves);
    CHECK(torn == 0);
    CHECK(failed == 0);
    CHECK(writer_failures.load() == 0);
}

namespace {

// Holds `mu` the way `holder` says, queues `first` then `second` behind it,
// releases, and returns the order the two were admitted in.
template <typename Hold, typename Release, typename First, typename Second>
std::vector<std::string> AdmissionOrder(FairSharedMutex& mu, Hold hold, Release release,
                                        First first, Second second) {
    std::mutex order_mu;
    std::vector<std::string> order;
    const auto record = [&](const char* who) {
        const std::lock_guard<std::mutex> lock(order_mu);
        order.emplace_back(who);
    };
    const auto queued = [&](std::uint64_t n) {
        while (mu.queued_for_testing() < n) std::this_thread::yield();
    };
    hold();
    std::thread a([&] { first(record); });
    queued(1);
    std::thread b([&] { second(record); });
    queued(2);
    release();
    a.join();
    b.join();
    return order;
}

}  // namespace

TEST_CASE("the history lock admits a writer before a reader that came after it",
          "[cost_tracker][storage][lock]") {
    // A reader arriving while others read must not slip past a waiting
    // writer: overlapping reads would then hold the appends off for good
    // (glibc's std::shared_mutex lets it in).
    FairSharedMutex mu;
    const auto order = AdmissionOrder(
        mu, [&] { mu.lock_shared(); }, [&] { mu.unlock_shared(); },
        [&](auto record) {
            const std::unique_lock<FairSharedMutex> lock(mu);
            record("writer");
        },
        [&](auto record) {
            const std::shared_lock<FairSharedMutex> lock(mu);
            record("reader");
        });
    CHECK(order == std::vector<std::string>{"writer", "reader"});
}

TEST_CASE("the history lock admits a reader before a writer that came after it",
          "[cost_tracker][storage][lock]") {
    // A writer arriving behind a waiting reader must not go first: a run
    // of writes would then hold the reads off for as long as it lasts
    // (libc++'s std::shared_mutex lets it in).
    FairSharedMutex mu;
    const auto order = AdmissionOrder(
        mu, [&] { mu.lock(); }, [&] { mu.unlock(); },
        [&](auto record) {
            const std::shared_lock<FairSharedMutex> lock(mu);
            record("reader");
        },
        [&](auto record) {
            const std::unique_lock<FairSharedMutex> lock(mu);
            record("writer");
        });
    CHECK(order == std::vector<std::string>{"reader", "writer"});
}

TEST_CASE("readers queued back to back hold the history lock together",
          "[cost_tracker][storage][lock]") {
    FairSharedMutex mu;
    mu.lock();
    std::atomic<int> inside{0};
    const auto read = [&] {
        const std::shared_lock<FairSharedMutex> lock(mu);
        // Each waits for the other inside: two readers that could not
        // share would never both get here, and never leave.
        inside.fetch_add(1);
        while (inside.load() < 2) std::this_thread::yield();
    };
    std::thread a(read);
    while (mu.queued_for_testing() < 1) std::this_thread::yield();
    std::thread b(read);
    while (mu.queued_for_testing() < 2) std::this_thread::yield();
    mu.unlock();
    a.join();
    b.join();
    CHECK(inside.load() == 2);
}

// --- pre-1.3 review fixes ---------------------------------------------------

TEST_CASE("a Save refuses an empty session id, as an append does",
          "[cost_tracker][storage][regression]") {
    Harness harness;
    SessionHistory history;
    history.turns.push_back(TurnAt(0, "m1", 1));
    CHECK_THROWS(harness.store.Save("", history));
    CHECK(harness.store.SessionIds().empty());
}

TEST_CASE("a Save deletes every chunk its head does not count, strays included",
          "[cost_tracker][storage][regression]") {
    // Only the replaced generation's counted chunks went: what a failed
    // write or a failed cleanup left stayed in storage for good.
    Harness harness;
    SessionHistory saved;
    for (std::int64_t i = 0; i < 2000; ++i) saved.turns.push_back(TurnAt(i, "m1", 1));
    harness.store.Save("s1", saved);
    const std::string prefix = std::string(kHistoryChunkKeyPrefix) + "s1/";
    const std::string stray_gen = prefix + "77/0";
    const std::string past_count = prefix + "1/999";   // the generation the Save writes
    const std::string other_session = std::string(kHistoryChunkKeyPrefix) + "s10/0/0";
    harness.storage.Set(kStorageNamespace, stray_gen, "[]");
    harness.storage.Set(kStorageNamespace, past_count, "[]");
    harness.storage.Set(kStorageNamespace, other_session, "[]");

    harness.store.Save("s1", saved);

    const auto head = Head(harness, "s1");
    const auto keys = harness.storage.Keys(kStorageNamespace, prefix);
    CHECK(keys.size() == head["chunks"].get<std::size_t>());
    const std::string current = prefix + std::to_string(head["chunk_gen"].get<std::int64_t>()) + "/";
    for (const auto& key : keys) CHECK(key.rfind(current, 0) == 0);
    CHECK(harness.storage.Get(kStorageNamespace, other_session).has_value());
    CHECK(harness.store.Load("s1").turns.size() == 2000);
}

TEST_CASE("a head counting past any real history is corruption, not an overflow",
          "[cost_tracker][storage][regression]") {
    Harness harness;
    const std::string key = std::string(kSessionKeyPrefix) + "s1";
    harness.storage.Set(kStorageNamespace, key,
                        R"({"chunk_gen": 9223372036854775807, "chunks": 0, "turns": []})");
    CHECK_THROWS_WITH(harness.store.Load("s1"),
                      Catch::Matchers::ContainsSubstring("\"chunk_gen\""));
    CHECK_THROWS(harness.store.Save("s1", SessionHistory{}));
}

TEST_CASE("a session's write generation moves with its own writes alone",
          "[cost_tracker][storage]") {
    Harness harness;
    CHECK(harness.store.session_generation("a") == 0);
    harness.store.AppendTurn("a", "", "", TurnAt(0, "m1", 1));
    const auto a = harness.store.session_generation("a");
    CHECK(a != 0);
    harness.store.AppendTurn("b", "", "", TurnAt(0, "m1", 1));
    CHECK(harness.store.session_generation("a") == a);
    // Seen through another store over the same storage, as the generation is.
    CostStore other(&harness.storage);
    other.Save("a", SessionHistory{});
    CHECK(harness.store.session_generation("a") > a);
}

TEST_CASE("a Save that would store a generation the next read refuses writes nothing",
          "[cost_tracker][storage][regression]") {
    Harness harness;
    const std::string key = std::string(kSessionKeyPrefix) + "s1";
    const std::string head = R"({"chunk_gen": 2147483647, "chunks": 1, "turns": []})";
    harness.storage.Set(kStorageNamespace, key, head);
    CHECK_THROWS(harness.store.Save("s1", SessionHistory{}));
    CHECK(harness.storage.Get(kStorageNamespace, key) == std::optional<std::string>(head));
}
