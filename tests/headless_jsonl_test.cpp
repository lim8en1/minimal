// `minimal run --output-format jsonl`'s line per ServerEvent (headless_jsonl.hpp).

#include <string>

#include <catch2/catch_test_macros.hpp>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

#include "minimal/client/headless_jsonl.hpp"
#include "minimal/v1/session_service.pb.h"

using minimal::client::ServerEventToJsonLine;
namespace v1 = minimal::v1;

namespace {

// Sets the oneof member `field` of `message` to its default sub-message, by
// reflection: every payload kind, including ones added after this test.
void SetMember(google::protobuf::Message& message, const google::protobuf::FieldDescriptor* field) {
    REQUIRE(field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE);
    message.GetReflection()->MutableMessage(&message, field);
}

}  // namespace

TEST_CASE("every ServerEvent kind has its own line type", "[headless_jsonl]") {
    const auto* oneof = v1::ServerEvent::descriptor()->FindOneofByName("payload");
    REQUIRE(oneof != nullptr);
    for (int i = 0; i < oneof->field_count(); ++i) {
        const auto* field = oneof->field(i);
        v1::ServerEvent event;
        event.set_session_id("s1");
        SetMember(event, field);
        const auto line = ServerEventToJsonLine(event);
        INFO(field->name());
        CHECK(line.at("type") != "event");
        // The header's contract: every line names its session, so a consumer
        // of several interleaved runs can route each line without state.
        CHECK(line.value("session_id", "") == "s1");
    }
}

TEST_CASE("every stream event kind has its own line type", "[headless_jsonl]") {
    const auto* oneof = v1::StreamEvent::descriptor()->FindOneofByName("event");
    REQUIRE(oneof != nullptr);
    for (int i = 0; i < oneof->field_count(); ++i) {
        const auto* field = oneof->field(i);
        v1::ServerEvent event;
        event.set_session_id("s1");
        SetMember(*event.mutable_stream_event(), field);
        const auto line = ServerEventToJsonLine(event);
        INFO(field->name());
        CHECK(line.at("type") != "stream_event");
        CHECK(line.value("session_id", "") == "s1");
    }
}

TEST_CASE("an event this build does not know prints as a bare event", "[headless_jsonl]") {
    v1::ServerEvent event;
    event.set_session_id("s1");
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "event");
    CHECK(line.at("session_id") == "s1");
}

TEST_CASE("turn_completed carries the turn's usage, result and failure", "[headless_jsonl]") {
    v1::ServerEvent event;
    event.set_session_id("s1");
    auto* done = event.mutable_turn_completed();
    done->set_stop_reason(v1::STOP_REASON_END_TURN);
    done->mutable_usage()->set_input_tokens(480);
    done->mutable_usage()->set_output_tokens(145);
    done->mutable_usage()->set_cache_read_input_tokens(7);
    done->set_usage_estimated(true);
    done->set_result_json(R"({"ok": true})");
    done->set_result_failure("no input");

    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "turn_completed");
    CHECK(line.at("stop_reason") == "STOP_REASON_END_TURN");
    CHECK(line.at("usage").at("input_tokens") == 480);
    CHECK(line.at("usage").at("output_tokens") == 145);
    CHECK(line.at("usage").at("cache_read_input_tokens") == 7);
    CHECK(line.at("usage").at("cache_creation_input_tokens") == 0);
    CHECK(line.at("usage_estimated") == true);
    CHECK(line.at("result") == nlohmann::json{{"ok", true}});
    CHECK(line.at("failure") == "no input");
}

TEST_CASE("a provider round's usage is its own line, mid-turn", "[headless_jsonl]") {
    v1::ServerEvent event;
    event.mutable_stream_event()->mutable_usage()->mutable_usage()->set_output_tokens(12);
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "usage");
    CHECK(line.at("usage").at("output_tokens") == 12);
}

TEST_CASE("tool_execution carries the input when started and the outcome when done",
          "[headless_jsonl]") {
    v1::ServerEvent started;
    auto* tool = started.mutable_tool_execution();
    tool->set_tool_use_id("t1");
    tool->set_tool_name("bash");
    tool->set_started(true);
    (*tool->mutable_input()->mutable_fields())["command"].set_string_value("ls");
    const auto start_line = ServerEventToJsonLine(started);
    CHECK(start_line.at("tool_use_id") == "t1");
    CHECK(start_line.at("input") == nlohmann::json{{"command", "ls"}});
    CHECK_FALSE(start_line.contains("duration_ms"));

    v1::ServerEvent finished;
    auto* end = finished.mutable_tool_execution();
    end->set_tool_use_id("t1");
    end->set_tool_name("bash");
    end->set_is_error(true);
    end->set_summary("exit 2");
    end->set_duration_ms(40);
    // The server sends the input on the finish event too: not repeated.
    (*end->mutable_input()->mutable_fields())["command"].set_string_value("ls");
    const auto end_line = ServerEventToJsonLine(finished);
    CHECK(end_line.at("started") == false);
    CHECK(end_line.at("is_error") == true);
    CHECK(end_line.at("summary") == "exit 2");
    CHECK(end_line.at("duration_ms") == 40);
    CHECK_FALSE(end_line.contains("input"));
}

TEST_CASE("session_metadata names the model and preset", "[headless_jsonl]") {
    v1::ServerEvent event;
    auto* meta = event.mutable_session_metadata();
    meta->set_model("main/test-model");
    meta->set_agent_preset("build");
    meta->set_context_window_tokens(128000);
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "session_metadata");
    CHECK(line.at("model") == "main/test-model");
    CHECK(line.at("agent_preset") == "build");
    CHECK(line.at("context_window_tokens") == 128000);
}

TEST_CASE("a partial session_metadata leaves its unchanged fields out", "[headless_jsonl]") {
    v1::ServerEvent event;
    event.mutable_session_metadata()->set_name("Say hi");
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("name") == "Say hi");
    CHECK_FALSE(line.contains("model"));
    CHECK_FALSE(line.contains("agent_preset"));
    CHECK_FALSE(line.contains("context_window_tokens"));
    CHECK(line.at("paused") == false);
}

TEST_CASE("a notice is its own line type, not an error", "[headless_jsonl]") {
    v1::ServerEvent event;
    event.mutable_notice()->set_message("content ignored");
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "notice");
    CHECK(line.at("message") == "content ignored");
}

TEST_CASE("a retry notice carries the retry in band", "[headless_jsonl]") {
    v1::ServerEvent event;
    auto* notice = event.mutable_notice();
    notice->set_message("model request failed -- retry 1/8 in 1s");
    auto* retry = notice->mutable_retry();
    retry->set_attempt(1);
    retry->set_max_retries(8);
    retry->set_delay_ms(1000);
    retry->mutable_error()->set_category(v1::LLM_ERROR_CATEGORY_RATE_LIMIT);
    retry->mutable_error()->set_message("slow down");
    retry->mutable_error()->set_http_status(429);
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "notice");
    const auto& fields = line.at("retry");
    CHECK(fields.at("attempt") == 1);
    CHECK(fields.at("max_retries") == 8);
    CHECK(fields.at("delay_ms") == 1000);
    CHECK(fields.at("category") == "LLM_ERROR_CATEGORY_RATE_LIMIT");
    CHECK(fields.at("error") == "slow down");
    CHECK(fields.at("http_status") == 429);

    v1::ServerEvent plain;
    plain.mutable_notice()->set_message("content ignored");
    CHECK_FALSE(ServerEventToJsonLine(plain).contains("retry"));
    CHECK_FALSE(ServerEventToJsonLine(plain).contains("fallback"));
}

TEST_CASE("a fallback notice and the turn it served carry the models in band",
          "[headless_jsonl][fallback]") {
    v1::ServerEvent event;
    auto* notice = event.mutable_notice();
    notice->set_message("model main/m unavailable -- this turn continues on fb/one");
    auto* fallback = notice->mutable_fallback();
    fallback->set_from_model("main/m");
    fallback->set_to_model("fb/one");
    fallback->set_index(1);
    fallback->set_count(2);
    fallback->mutable_error()->set_category(v1::LLM_ERROR_CATEGORY_SERVER_ERROR);
    fallback->mutable_error()->set_message("overloaded");
    fallback->mutable_error()->set_http_status(529);
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("type") == "notice");
    CHECK_FALSE(line.contains("retry"));
    const auto& fields = line.at("fallback");
    CHECK(fields.at("from_model") == "main/m");
    CHECK(fields.at("to_model") == "fb/one");
    CHECK(fields.at("index") == 1);
    CHECK(fields.at("count") == 2);
    CHECK(fields.at("category") == "LLM_ERROR_CATEGORY_SERVER_ERROR");
    CHECK(fields.at("error") == "overloaded");
    CHECK(fields.at("http_status") == 529);

    v1::ServerEvent done;
    done.mutable_turn_completed()->set_stop_reason(v1::STOP_REASON_END_TURN);
    CHECK_FALSE(ServerEventToJsonLine(done).contains("fallback_model"));
    done.mutable_turn_completed()->set_fallback_model("fb/one");
    CHECK(ServerEventToJsonLine(done).at("fallback_model") == "fb/one");
}

TEST_CASE("error says whether it is retryable and what kind it is", "[headless_jsonl]") {
    v1::ServerEvent event;
    auto* error = event.mutable_error();
    error->set_message("rate limited");
    error->set_is_retryable(true);
    error->set_http_status(429);
    const auto line = ServerEventToJsonLine(event);
    CHECK(line.at("message") == "rate limited");
    CHECK(line.at("retryable") == true);
    CHECK(line.at("http_status") == 429);
    CHECK(line.contains("category"));
}

TEST_CASE("a command's own run is marked, so it never passes for a tool call",
          "[headless_jsonl]") {
    v1::ServerEvent event;
    auto* run = event.mutable_tool_execution();
    run->set_tool_name("source: diff");
    run->set_started(true);
    run->set_command_request_id("cmd-1");
    CHECK(ServerEventToJsonLine(event).at("command_request_id") == "cmd-1");

    v1::ServerEvent tool_call;
    tool_call.mutable_tool_execution()->set_tool_name("bash");
    CHECK_FALSE(ServerEventToJsonLine(tool_call).contains("command_request_id"));
}

TEST_CASE("a plugin's stop carries its stable code on the error and turn_completed lines",
          "[headless_jsonl][stop_code]") {
    v1::ServerEvent error;
    error.mutable_error()->set_message("the turn was stopped by plugin 'cost-tracker': ...");
    error.mutable_error()->set_plugin("cost-tracker");
    error.mutable_error()->set_code("group_budget");
    CHECK(ServerEventToJsonLine(error).at("stop_code") == "cost-tracker.group_budget");

    v1::ServerEvent done;
    done.mutable_turn_completed()->set_stop_reason(v1::STOP_REASON_GUARDED);
    done.mutable_turn_completed()->set_stop_plugin("repetition-guard");
    done.mutable_turn_completed()->set_stop_code("repeated_round");
    CHECK(ServerEventToJsonLine(done).at("stop_code") == "repetition-guard.repeated_round");

    // A plugin that gave no code: its name alone, on both lines. No plugin:
    // no field, whatever code rides along.
    done.mutable_turn_completed()->set_stop_code("");
    CHECK(ServerEventToJsonLine(done).at("stop_code") == "repetition-guard");
    error.mutable_error()->set_code("");
    CHECK(ServerEventToJsonLine(error).at("stop_code") == "cost-tracker");
    error.mutable_error()->set_plugin("");
    error.mutable_error()->set_code("group_budget");
    CHECK_FALSE(ServerEventToJsonLine(error).contains("stop_code"));
    done.mutable_turn_completed()->set_stop_plugin("");
    done.mutable_turn_completed()->set_stop_code("repeated_round");
    CHECK_FALSE(ServerEventToJsonLine(done).contains("stop_code"));
    v1::ServerEvent plain;
    plain.mutable_error()->set_message("bad request");
    CHECK_FALSE(ServerEventToJsonLine(plain).contains("stop_code"));
    CHECK(minimal::client::QualifiedStopCode("", "x").empty());
    CHECK(minimal::client::QualifiedStopCode("p", "") == "p");
}

TEST_CASE("the lines carry the ids and positions a script correlates by", "[headless_jsonl]") {
    SECTION("a refusal, a command's result and an acceptance name their submission") {
        v1::ServerEvent error;
        error.mutable_error()->set_request_id("r-1");
        CHECK(ServerEventToJsonLine(error).at("request_id") == "r-1");
        v1::ServerEvent result;
        result.mutable_command_result()->set_request_id("r-2");
        CHECK(ServerEventToJsonLine(result).at("request_id") == "r-2");
        v1::ServerEvent queued;
        queued.mutable_turn_queued()->set_request_id("r-3");
        CHECK(ServerEventToJsonLine(queued).at("request_id") == "r-3");
        // None given, none printed.
        CHECK_FALSE(ServerEventToJsonLine(v1::ServerEvent{}).contains("request_id"));
    }
    SECTION("a plugin prompt carries its payload") {
        v1::ServerEvent event;
        event.mutable_plugin_prompt()->set_payload_json(R"({"q":1})");
        CHECK(ServerEventToJsonLine(event).at("payload_json") == R"({"q":1})");
    }
    SECTION("a resync says what was running") {
        v1::ServerEvent event;
        auto* resync = event.mutable_resync_required();
        resync->set_reason("overflow");
        resync->set_turn_in_flight(true);
        resync->set_running_turn_id(7);
        resync->set_turns_completed(3);
        const auto line = ServerEventToJsonLine(event);
        CHECK(line.at("turn_in_flight") == true);
        CHECK(line.at("running_turn_id") == 7);
        CHECK(line.at("turns_completed") == 3);
    }
    SECTION("a compaction says where it folded") {
        v1::ServerEvent event;
        event.mutable_compaction()->set_at_seq(40);
        event.mutable_compaction()->set_boundary_seq(31);
        const auto line = ServerEventToJsonLine(event);
        CHECK(line.at("at_seq") == 40);
        CHECK(line.at("boundary_seq") == 31);
    }
}
