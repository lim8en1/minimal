#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "deadline.hpp"
#include "minimal/rpc/wire_confirmation_broker.hpp"

using namespace minimal;
using minimal::testing::RunInBackground;
using namespace std::chrono_literals;

namespace {

// The three objects a confirmation round-trip needs -- mirrors
// wire_permission_checker_test.cpp's Harness, since both run on WirePrompt.
struct Harness {
    rpc::EventBroadcaster broadcaster{"sess-1"};
    rpc::EventBroadcaster::Handle subscriber = broadcaster.Subscribe();
    rpc::PendingRequests pending;
    rpc::WireConfirmationBroker broker{"sess-1", broadcaster, pending};

    std::optional<v1::ServerEvent> Pop() { return broadcaster.Pop(subscriber); }
    std::size_t size() const { return broadcaster.queued(subscriber); }
};

// sessions.unattended_prompt_timeout_seconds set to a real, short bound.
struct TimeoutHarness {
    rpc::EventBroadcaster broadcaster{"sess-1"};
    rpc::EventBroadcaster::Handle subscriber = broadcaster.Subscribe();
    rpc::PendingRequests pending;
    rpc::WireConfirmationBroker broker{"sess-1", broadcaster, pending, 20ms};

    // Reads the prompt and then DETACHES: the unattended bound only runs while
    // no client is attached, so the timeout cases model the client going away.
    std::optional<v1::ServerEvent> Pop() {
        auto event = broadcaster.Pop(subscriber);
        broadcaster.Unsubscribe(subscriber);
        return event;
    }
};

commands::ConfirmationRequest Question() {
    commands::ConfirmationRequest request;
    request.kind = "command_confirmation";
    request.title = "Delete the branch?";
    request.detail = "This cannot be undone.";
    request.options = {"yes", "no"};
    return request;
}

}  // namespace

TEST_CASE("a confirmation request round-trips to a chosen option", "[wire_confirmation]") {
    auto harness = std::make_shared<Harness>();

    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    REQUIRE(event->has_confirmation_request());
    const auto& request = event->confirmation_request();
    CHECK(event->session_id() == "sess-1");
    CHECK(request.kind() == "command_confirmation");
    CHECK(request.title() == "Delete the branch?");
    CHECK(request.detail() == "This cannot be undone.");
    REQUIRE(request.options_size() == 2);
    CHECK(request.options(0) == "yes");
    CHECK_FALSE(request.request_id().empty());

    CHECK_FALSE(answered.WaitFor(50ms));  // established: genuinely blocked

    CHECK(harness->pending.Resolve(request.request_id(), rpc::ConfirmationAnswer{"yes"}));

    REQUIRE(answered.Ready());
    const auto response = answered.Get();
    CHECK(response.answered());
    CHECK(response.chosen_option == "yes");
}

TEST_CASE("an unattended confirmation with a configured timeout answers empty rather than "
         "hanging forever",
         "[wire_confirmation][S5]") {
    auto harness = std::make_shared<TimeoutHarness>();

    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());

    REQUIRE(answered.Ready());  // the 20ms timeout elapses well inside the 2s deadline
    CHECK_FALSE(answered.Get().answered());
}

TEST_CASE("an answer arriving before the timeout still wins", "[wire_confirmation][S5]") {
    auto harness = std::make_shared<TimeoutHarness>();

    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    const auto& request = event->confirmation_request();

    CHECK(harness->pending.Resolve(request.request_id(), rpc::ConfirmationAnswer{"no"}));

    REQUIRE(answered.Ready());
    CHECK(answered.Get().chosen_option == "no");
}

TEST_CASE("an option the request never offered is refused", "[wire_confirmation]") {
    auto harness = std::make_shared<Harness>();
    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    const std::string id = event->confirmation_request().request_id();
    harness->pending.Resolve(id, rpc::ConfirmationAnswer{"maybe"});

    REQUIRE(answered.Ready());
    CHECK_FALSE(answered.Get().answered());
}

TEST_CASE("a confirmation's text is scrubbed for the wire; the answer maps back as offered",
          "[wire_confirmation][regression]") {
    // The bug: these fields went out raw, so one invalid byte (a project
    // root named in the detail) made the event unparsable for the client
    // and the worker waited on an answer that could never come.
    const std::string bad = std::string("x\xFFy");
    auto harness = std::make_shared<Harness>();
    auto answered = RunInBackground([harness, bad] {
        commands::ConfirmationRequest request = Question();
        request.title = bad;
        request.detail = bad;
        request.options = {bad, "no"};
        return harness->broker.RequestConfirmation(request);
    });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    v1::ServerEvent reparsed;
    CHECK(reparsed.ParseFromString(event->SerializeAsString()));
    const auto& wire = event->confirmation_request();
    CHECK(wire.title() == "x\xEF\xBF\xBDy");
    CHECK(wire.detail() == "x\xEF\xBF\xBDy");
    REQUIRE(wire.options_size() == 2);
    CHECK(wire.options(0) == "x\xEF\xBF\xBDy");

    // The client answers with the option it was shown; the caller gets its own.
    harness->pending.Resolve(wire.request_id(), rpc::ConfirmationAnswer{wire.options(0)});
    REQUIRE(answered.Ready());
    CHECK(answered.Get().chosen_option == bad);
}

TEST_CASE("two options the scrub makes one are no answer", "[wire_confirmation][regression]") {
    // Either could be the one the user picked: mapping to the first would
    // turn a pick of the second into the first.
    auto harness = std::make_shared<Harness>();
    auto answered = RunInBackground([harness] {
        commands::ConfirmationRequest request = Question();
        request.options = {std::string("x\xFFy"), std::string("x\xFEy")};
        return harness->broker.RequestConfirmation(request);
    });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    const auto& wire = event->confirmation_request();
    REQUIRE(wire.options_size() == 2);
    harness->pending.Resolve(wire.request_id(), rpc::ConfirmationAnswer{wire.options(1)});
    REQUIRE(answered.Ready());
    CHECK_FALSE(answered.Get().answered());
}

TEST_CASE("cancellation unblocks a waiting confirmation as unanswered", "[wire_confirmation]") {
    // Termination must not leave a worker parked on a confirmation nobody
    // will answer. Same reasoning as wire_permission_checker's equivalent
    // case: empty chosen_option is decided by "no usable answer arrived",
    // not by an accidental default.
    auto harness = std::make_shared<Harness>();
    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    REQUIRE(harness->Pop().has_value());
    CHECK_FALSE(answered.WaitFor(50ms));

    harness->pending.Shutdown();

    REQUIRE(answered.Ready());
    CHECK_FALSE(answered.Get().answered());
}

TEST_CASE("a permission answer delivered against a confirmation id fails structurally",
         "[wire_confirmation]") {
    // The typed variant makes cross-delivery a type mismatch, not a parse
    // outcome the broker had to remember to guard: a PermissionAnswer can
    // never be read as a ConfirmationAnswer, so the wrong-kind answer fails
    // closed before any option-matching happens at all.
    auto harness = std::make_shared<Harness>();
    auto answered =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });

    const auto event = harness->Pop();
    REQUIRE(event.has_value());
    const auto id = event->confirmation_request().request_id();
    // The wrong kind is refused and the prompt stays open for the right answer.
    CHECK_FALSE(harness->pending.Resolve(
        id, rpc::PermissionAnswer{tools::PermissionDecision::Allow, {}}));
    CHECK_FALSE(answered.WaitFor(50ms));
    CHECK(harness->pending.Resolve(id, rpc::ConfirmationAnswer{"yes"}));

    REQUIRE(answered.Ready());
    CHECK(answered.Get().answered());
}

TEST_CASE("each request gets its own correlation id", "[wire_confirmation]") {
    auto harness = std::make_shared<Harness>();

    auto first =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });
    const auto first_event = harness->Pop();
    REQUIRE(first_event.has_value());
    const std::string first_id = first_event->confirmation_request().request_id();
    harness->pending.Resolve(first_id, rpc::ConfirmationAnswer{"yes"});
    REQUIRE(first.Ready());

    auto second =
        RunInBackground([harness] { return harness->broker.RequestConfirmation(Question()); });
    const auto second_event = harness->Pop();
    REQUIRE(second_event.has_value());
    const std::string second_id = second_event->confirmation_request().request_id();
    CHECK(second_id != first_id);
    harness->pending.Resolve(second_id, rpc::ConfirmationAnswer{"no"});
    REQUIRE(second.Ready());
}

TEST_CASE("a confirmation names its safe option on the wire only when it was offered",
          "[wire_confirmation][safe_option]") {
    for (const auto& [safe, expected] : {std::pair<std::string, std::string>{"no", "no"},
                                         std::pair<std::string, std::string>{"maybe", ""},
                                         std::pair<std::string, std::string>{"", ""}}) {
        auto harness = std::make_shared<Harness>();
        auto question = Question();
        question.safe_option = safe;
        auto answered = RunInBackground(
            [harness, question] { return harness->broker.RequestConfirmation(question); });
        const auto event = harness->Pop();
        REQUIRE(event.has_value());
        REQUIRE(event->has_confirmation_request());
        CHECK(event->confirmation_request().safe_option() == expected);
        REQUIRE(harness->pending.Resolve(event->confirmation_request().request_id(),
                                         rpc::ConfirmationAnswer{"no"}));
        REQUIRE(answered.Ready());
        CHECK(answered.Get().chosen_option == "no");
    }
}
