#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "deadline.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/serial_executor.hpp"

using minimal::common::SerialExecutor;
using namespace std::chrono_literals;

TEST_CASE("SerialExecutor runs tasks in post order and survives a throwing one",
          "[serial_executor]") {
    SerialExecutor executor("test", 16, minimal::common::DefaultLogger());
    std::vector<int> ran;
    std::mutex mutex;
    for (int i = 0; i < 5; ++i) {
        REQUIRE(executor.TryPost([&, i] {
            if (i == 2) throw std::runtime_error("boom");
            std::lock_guard<std::mutex> lock(mutex);
            ran.push_back(i);
        }));
    }
    executor.WaitForIdle();
    CHECK(ran == std::vector<int>{0, 1, 3, 4});
}

TEST_CASE("SerialExecutor refuses posts once full or stopped", "[serial_executor]") {
    SerialExecutor executor("test", 1, minimal::common::DefaultLogger());
    std::mutex mutex;
    std::condition_variable cv;
    bool release = false;
    REQUIRE(executor.TryPost([&] {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [&] { return release; });
    }));
    // The worker may or may not have taken the first task yet; either way the
    // one-slot queue fills within two more posts.
    const bool second = executor.TryPost([] {});
    const bool third = executor.TryPost([] {});
    CHECK_FALSE((second && third));
    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    cv.notify_all();
    executor.Stop(SerialExecutor::Backlog::kRun);
    CHECK(executor.stopped());
    CHECK_FALSE(executor.TryPost([] {}));
    executor.WaitForIdle();  // nothing outstanding after a refused post
}

namespace {

// What the detached bodies below touch, owned through a shared_ptr: if Stop
// or WaitForIdle wedges, the test fails and unwinds while the abandoned
// thread is still running, and it must not be left holding references to
// a dead stack (tests/support/deadline.hpp). The executor is declared LAST
// so it is destroyed FIRST: its destructor joins the worker while the
// mutex, cv and counters its tasks use are still alive. Tasks capture the
// raw pointer, never the shared_ptr -- a task owning its own executor would
// destroy it on the worker thread.
struct DiscardState {
    std::mutex mutex;
    std::condition_variable cv;
    bool release = false;
    std::atomic<int> ran{0};
    std::promise<void> taken;
    SerialExecutor executor{"test", 64, minimal::common::DefaultLogger()};
};

}  // namespace

TEST_CASE("SerialExecutor::Stop(kDiscard) drops the backlog and leaves nothing outstanding",
          "[serial_executor]") {
    auto state = std::make_shared<DiscardState>();
    DiscardState* s = state.get();
    REQUIRE(s->executor.TryPost([s] {
        s->taken.set_value();
        std::unique_lock<std::mutex> lock(s->mutex);
        s->cv.wait(lock, [s] { return s->release; });
        ++s->ran;
    }));
    // In flight before the discard: a worker not yet scheduled would see the
    // first task as backlog too, and drop it with the rest.
    s->taken.get_future().wait();
    for (int i = 0; i < 10; ++i) REQUIRE(s->executor.TryPost([s] { ++s->ran; }));

    auto stopped = minimal::testing::RunInBackground([state] {
        state->executor.Stop(SerialExecutor::Backlog::kDiscard);
        return true;
    });
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->release = true;
    }
    s->cv.notify_all();
    REQUIRE(stopped.WaitFor(5s));

    auto idle = minimal::testing::RunInBackground([state] {
        state->executor.WaitForIdle();
        return true;
    });
    REQUIRE(idle.WaitFor(5s));
    // The in-flight task always completes; how many queued ones slipped in
    // before the discard is timing. What matters is that WaitForIdle returned.
    CHECK(s->ran.load() >= 1);
}

TEST_CASE("a task may stop its own executor: the backlog still runs and nothing deadlocks",
          "[serial_executor][invariant]") {
    // `ran` is shared, not a stack local: the body outlives a failed wait.
    // The body reports instead of asserting -- a REQUIRE thrown on the
    // detached thread would escape it and terminate the run.
    auto ran = std::make_shared<std::atomic<int>>(0);
    auto finished = minimal::testing::RunInBackground([ran] {
        SerialExecutor executor("test", 16, minimal::common::DefaultLogger());
        std::promise<void> both_posted;
        auto go = both_posted.get_future();
        bool posted = executor.TryPost([&] {
            go.wait();  // the second task is queued before the queue closes
            executor.Stop(SerialExecutor::Backlog::kRun);  // on the worker: no self-join
            ++*ran;
        });
        posted = executor.TryPost([ran] { ++*ran; }) && posted;
        both_posted.set_value();
        executor.WaitForIdle();
        return posted && executor.stopped() && !executor.TryPost([] {});  // the destructor joins
    });
    REQUIRE(finished.WaitFor(5s));
    CHECK(finished.Get());
    CHECK(ran->load() == 2);
}

TEST_CASE("SerialExecutor::WaitForIdle returns after the task's captures are destroyed",
          "[serial_executor][regression]") {
    // The worker counted the task finished before destroying its closure, so
    // a released waiter could tear down what those destructors still used.
    SerialExecutor executor("test", 4, minimal::common::DefaultLogger());
    auto released = std::make_shared<std::atomic<bool>>(false);
    auto capture = std::shared_ptr<int>(new int(0), [released](int* p) {
        released->store(true);
        delete p;
    });
    REQUIRE(executor.TryPost([capture] {}));
    capture.reset();
    executor.WaitForIdle();
    CHECK(released->load());
}
