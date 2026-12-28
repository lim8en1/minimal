// Pure-logic tier for the /subagents picker's row-building, mirroring
// agent_picker_model_test.cpp -- no FTXUI, no AppState, no network.

#include <catch2/catch_test_macros.hpp>

#include "session_rows.hpp"

using minimal::session_view::BuildSubagentPickerRows;
using minimal::session_view::SubagentPickerRow;

namespace {

minimal::v1::SessionSummary Child(std::string id, std::string name, bool live) {
    minimal::v1::SessionSummary s;
    s.set_session_id(std::move(id));
    s.set_name(std::move(name));
    s.set_is_live(live);
    s.set_message_count(3);
    return s;
}

}  // namespace

TEST_CASE("subagent picker rows: active children first, whatever the delivery order") {
    // Which children are listed is the server's filter (live_states); the
    // rows only order them.
    const std::vector<minimal::v1::SessionSummary> children = {
        Child("done-1", "finished child", false),
        Child("live-1", "running child", true),
        Child("done-2", "errored child", false),
    };

    const auto rows = BuildSubagentPickerRows(children, "");
    REQUIRE(rows.size() == 3);
    // Live FIRST, regardless of the delivery order the server sent.
    CHECK(rows[0].session_id == "live-1");
    CHECK(rows[0].is_live);
    // Ended after, in delivery order.
    CHECK(rows[1].session_id == "done-1");
    CHECK_FALSE(rows[1].is_live);
    CHECK(rows[2].session_id == "done-2");
}

TEST_CASE("subagent picker rows: the live state names the row's state") {
    auto waiting = Child("w", "asks", true);
    waiting.set_live_state(minimal::v1::SESSION_LIVE_STATE_WAITING);
    waiting.set_pending_prompt_kind("permission");
    auto idle = Child("i", "rests", true);
    idle.set_live_state(minimal::v1::SESSION_LIVE_STATE_IDLE);
    // Live but finished: an ended row, sorted with the ended ones.
    auto finished = Child("f", "finished", true);
    finished.set_live_state(minimal::v1::SESSION_LIVE_STATE_ENDED);
    finished.mutable_outcome()->set_stop_reason("end_turn");
    auto running = Child("r", "works", true);
    running.set_live_state(minimal::v1::SESSION_LIVE_STATE_RUNNING);

    const auto rows = BuildSubagentPickerRows({finished, waiting, idle, running}, "");
    REQUIRE(rows.size() == 4);
    CHECK(rows[0].label.find("waiting (permission)") != std::string::npos);
    CHECK(rows[1].label.find("idle") != std::string::npos);
    CHECK(rows[2].label.find("running") != std::string::npos);
    CHECK(rows[3].session_id == "f");
    CHECK(rows[3].label.find("ended ✓") != std::string::npos);
    // Done: no live dot, though the session is still open.
    CHECK(rows[3].label.rfind("\u25CF", 0) != 0);
}

TEST_CASE("subagent picker rows: a stored child is ended, a waiting one without a kind says so") {
    auto stored = Child("s", "stored", false);
    stored.set_live_state(minimal::v1::SESSION_LIVE_STATE_NOT_LIVE);
    auto waiting = Child("w", "asks", true);
    waiting.set_live_state(minimal::v1::SESSION_LIVE_STATE_WAITING);
    waiting.set_pending_prompt_kind("\x1b\x07");  // nothing printable left
    const auto rows = BuildSubagentPickerRows({stored, waiting}, "");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].session_id == "w");
    CHECK(rows[0].label.find("waiting  ") != std::string::npos);
    CHECK(rows[0].label.find("()") == std::string::npos);
    CHECK(rows[1].label.find("ended") != std::string::npos);
}

TEST_CASE("subagent picker rows: filter matches name or session id") {
    const std::vector<minimal::v1::SessionSummary> children = {
        Child("id-abc", "run the tests", true),
        Child("id-xyz", "write the docs", false),
    };

    SECTION("on the name, case-insensitively") {
        const auto rows = BuildSubagentPickerRows(children, "TESTS");
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].session_id == "id-abc");
    }
    SECTION("on the session id") {
        const auto rows = BuildSubagentPickerRows(children, "xyz");
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].session_id == "id-xyz");
    }
}

TEST_CASE("subagent picker rows: a nameless child labels itself with the session id") {
    // Subagent rows are created nameless server-side; the raw id (truncated)
    // beats an empty label.
    const std::vector<minimal::v1::SessionSummary> children = {Child("0123456789abcdef", "", true)};

    const auto rows = BuildSubagentPickerRows(children, "");
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].label.find("0123456789ab") != std::string::npos);
}

TEST_CASE("subagent picker rows: the label states running vs ended") {
    const std::vector<minimal::v1::SessionSummary> children = {
        Child("live-1", "a live child", true),
        Child("done-1", "an ended child", false),
    };

    const auto rows = BuildSubagentPickerRows(children, "");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].label.find("running") != std::string::npos);
    CHECK(rows[1].label.find("ended") != std::string::npos);
}

TEST_CASE("subagent picker rows: an empty child list returns an empty list") {
    CHECK(BuildSubagentPickerRows({}, "").empty());
}

TEST_CASE("children rows: a launched run says so, and an ended child its outcome",
          "[session_view][retention]") {
    auto sub = Child("sub-1", "explorer", false);
    sub.set_launched_by_session_id("parent");
    sub.set_depth(1);
    sub.mutable_outcome()->set_stop_reason("end_turn");
    auto run = Child("run-1", "node", false);
    run.mutable_outcome()->set_stop_reason("end_turn");
    run.mutable_outcome()->set_failure("tests failed");
    auto cut = Child("run-2", "node two", false);
    cut.mutable_outcome()->set_stop_reason("max_tokens");
    const auto rows = BuildSubagentPickerRows({sub, run, cut}, "");
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].label.find("explorer") != std::string::npos);
    CHECK(rows[0].label.find("run ") == std::string::npos);
    CHECK(rows[0].label.find("ended ✓") != std::string::npos);
    CHECK(rows[1].label.find("run node") != std::string::npos);
    CHECK(rows[1].label.find("ended ✗") != std::string::npos);
    CHECK(rows[2].label.find("ended …") != std::string::npos);
}
