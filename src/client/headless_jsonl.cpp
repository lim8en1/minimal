#include "minimal/client/headless_jsonl.hpp"

#include <string>

#include "minimal/proto/struct_json.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client {
namespace {

nlohmann::json UsageJson(const v1::Usage& usage) {
    return {{"input_tokens", usage.input_tokens()},
            {"output_tokens", usage.output_tokens()},
            {"cache_read_input_tokens", usage.cache_read_input_tokens()},
            {"cache_creation_input_tokens", usage.cache_creation_input_tokens()}};
}

void StreamEventFields(const v1::StreamEvent& stream, nlohmann::json& line) {
    if (stream.has_text_delta()) {
        line["type"] = "text_delta";
        line["text"] = stream.text_delta().text();
    } else if (stream.has_thinking_delta()) {
        line["type"] = "thinking_delta";
        line["text"] = stream.thinking_delta().text();
    } else if (stream.has_message_start()) {
        line["type"] = "message_start";
        line["model"] = stream.message_start().model();
    } else if (stream.has_tool_use_start()) {
        line["type"] = "tool_use_start";
        line["tool_use_id"] = stream.tool_use_start().id();
        line["tool_name"] = stream.tool_use_start().name();
    } else if (stream.has_tool_use_input_delta()) {
        // Fragments; the whole input arrives parsed on tool_execution.
        line["type"] = "tool_use_input_delta";
        line["partial_json"] = stream.tool_use_input_delta().partial_json();
    } else if (stream.has_content_block_stop()) {
        line["type"] = "content_block_stop";
    } else if (stream.has_message_delta()) {
        line["type"] = "message_delta";
        line["stop_reason"] = v1::StopReason_Name(stream.message_delta().stop_reason());
    } else if (stream.has_usage()) {
        // One provider round's usage, as it lands -- before the turn ends.
        line["type"] = "usage";
        line["usage"] = UsageJson(stream.usage().usage());
    } else if (stream.has_message_stop()) {
        line["type"] = "message_stop";
    } else {
        line["type"] = "stream_event";
    }
}

void ToolExecutionFields(const v1::ToolExecutionEvent& tool, nlohmann::json& line) {
    line["type"] = "tool_execution";
    line["tool_use_id"] = tool.tool_use_id();
    line["tool_name"] = tool.tool_name();
    line["started"] = tool.started();
    // On the start line only: the server sends the input on the finish event
    // too, and a script already has it from the start.
    if (tool.started() && tool.has_input()) line["input"] = proto::StructToJson(tool.input());
    if (tool.has_is_error()) line["is_error"] = tool.is_error();
    if (!tool.summary().empty()) line["summary"] = tool.summary();
    if (!tool.started()) line["duration_ms"] = tool.duration_ms();
    // A /-command's own work (a commands-md source), not a model tool call.
    if (!tool.command_request_id().empty()) {
        line["command_request_id"] = tool.command_request_id();
    }
}

void TurnCompletedFields(const v1::TurnCompletedEvent& done, nlohmann::json& line) {
    line["type"] = "turn_completed";
    line["stop_reason"] = v1::StopReason_Name(done.stop_reason());
    line["hit_max_turns"] = done.hit_max_turns();
    line["usage"] = UsageJson(done.usage());
    // The provider reported no usage (the zero-usage proxy gap): the counts
    // are the harness's estimate, not a bill.
    line["usage_estimated"] = done.usage_estimated();
    // The structured result IN BAND as JSON, not a string to re-parse. The
    // server serialized it from a parsed value, so a parse failure is a bug;
    // it degrades to the raw string rather than dropping the result.
    if (const std::string& result = done.result_json(); !result.empty()) {
        line["result"] = nlohmann::json::parse(result, nullptr, /*allow_exceptions=*/false);
        if (line["result"].is_discarded()) line["result"] = result;
    }
    if (!done.result_failure().empty()) line["failure"] = done.result_failure();
    if (!done.stop_plugin().empty()) {
        line["stop_code"] = QualifiedStopCode(done.stop_plugin(), done.stop_code());
    }
    // A fallback model served the turn: it succeeded, degraded.
    if (!done.fallback_model().empty()) line["fallback_model"] = done.fallback_model();
}

}  // namespace

std::string QualifiedStopCode(const std::string& plugin, const std::string& code) {
    if (plugin.empty()) return {};
    return code.empty() ? plugin : plugin + "." + code;
}

nlohmann::json ServerEventToJsonLine(const v1::ServerEvent& event) {
    nlohmann::json line;
    line["session_id"] = event.session_id();
    switch (event.payload_case()) {
        case v1::ServerEvent::kStreamEvent:
            StreamEventFields(event.stream_event(), line);
            break;
        case v1::ServerEvent::kToolExecution:
            ToolExecutionFields(event.tool_execution(), line);
            break;
        case v1::ServerEvent::kToolOutputDelta:
            line["type"] = "tool_output_delta";
            line["tool_use_id"] = event.tool_output_delta().tool_use_id();
            line["chunk"] = event.tool_output_delta().chunk();
            break;
        case v1::ServerEvent::kPermissionRequest: {
            const auto& request = event.permission_request();
            line["type"] = "permission_request";
            line["request_id"] = request.request_id();
            line["tool_name"] = request.tool_name();
            line["summary"] = request.summary();
            if (!request.reason().empty()) line["reason"] = request.reason();
            break;
        }
        case v1::ServerEvent::kConfirmationRequest: {
            const auto& request = event.confirmation_request();
            line["type"] = "confirmation_request";
            line["request_id"] = request.request_id();
            line["kind"] = request.kind();
            line["title"] = request.title();
            break;
        }
        case v1::ServerEvent::kCommandResult: {
            const auto& result = event.command_result();
            line["type"] = "command_result";
            if (!result.request_id().empty()) line["request_id"] = result.request_id();
            line["status"] = v1::CommandStatus_Name(result.status());
            line["message"] = result.message();
            line["submitted_turn"] = result.submitted_turn();
            break;
        }
        case v1::ServerEvent::kSessionLaunched: {
            const auto& launched = event.session_launched();
            line["type"] = "session_launched";
            line["launched_session_id"] = launched.session_id();
            line["launched_by"] = launched.launched_by_session_id();
            line["root"] = launched.root_session_id();
            line["depth"] = launched.depth();
            line["title"] = launched.title();
            line["agent_preset"] = launched.agent_preset();
            line["owned"] = launched.owned();
            line["generation"] = launched.generation();
            break;
        }
        case v1::ServerEvent::kSessionLaunchEnded: {
            const auto& ended = event.session_launch_ended();
            line["type"] = "session_launch_ended";
            line["launched_session_id"] = ended.session_id();
            line["launched_by"] = ended.launched_by_session_id();
            line["root"] = ended.root_session_id();
            line["stop_reason"] = v1::StopReason_Name(ended.stop_reason());
            line["session_ended"] = ended.session_ended();
            line["generation"] = ended.generation();
            break;
        }
        case v1::ServerEvent::kSessionMetadata: {
            // A partial update (a rename sends the name alone): an empty
            // field is "unchanged", so it is left out rather than printed as
            // "" -- the TUI reads it the same way (state.cpp). `paused` rides
            // every emission.
            const auto& meta = event.session_metadata();
            line["type"] = "session_metadata";
            if (!meta.name().empty()) line["name"] = meta.name();
            if (!meta.agent_preset().empty()) line["agent_preset"] = meta.agent_preset();
            if (!meta.model().empty()) line["model"] = meta.model();
            if (!meta.permission_mode().empty()) line["permission_mode"] = meta.permission_mode();
            if (meta.context_window_tokens() > 0) {
                line["context_window_tokens"] = meta.context_window_tokens();
            }
            line["paused"] = meta.paused();
            break;
        }
        case v1::ServerEvent::kError: {
            const auto& error = event.error();
            line["type"] = "error";
            line["message"] = error.message();
            line["category"] = v1::LlmErrorCategory_Name(error.category());
            line["retryable"] = error.is_retryable();
            // A refusal names the submission it refuses; a script matches it
            // to the turn_queued/command it sent.
            if (!error.request_id().empty()) line["request_id"] = error.request_id();
            if (error.has_http_status()) line["http_status"] = error.http_status();
            if (!error.plugin().empty()) {
                line["stop_code"] = QualifiedStopCode(error.plugin(), error.code());
            }
            break;
        }
        case v1::ServerEvent::kNotice: {
            const auto& notice = event.notice();
            line["type"] = "notice";
            line["message"] = notice.message();
            if (notice.has_retry()) {
                const auto& retry = notice.retry();
                nlohmann::json fields;
                fields["attempt"] = retry.attempt();
                fields["max_retries"] = retry.max_retries();
                fields["delay_ms"] = retry.delay_ms();
                fields["category"] = v1::LlmErrorCategory_Name(retry.error().category());
                fields["error"] = retry.error().message();
                if (retry.error().has_http_status()) {
                    fields["http_status"] = retry.error().http_status();
                }
                line["retry"] = std::move(fields);
            }
            if (notice.has_fallback()) {
                const auto& fallback = notice.fallback();
                nlohmann::json fields;
                fields["from_model"] = fallback.from_model();
                fields["to_model"] = fallback.to_model();
                fields["index"] = fallback.index();
                fields["count"] = fallback.count();
                fields["category"] = v1::LlmErrorCategory_Name(fallback.error().category());
                fields["error"] = fallback.error().message();
                if (fallback.error().has_http_status()) {
                    fields["http_status"] = fallback.error().http_status();
                }
                line["fallback"] = std::move(fields);
            }
            break;
        }
        case v1::ServerEvent::kTurnCompleted:
            TurnCompletedFields(event.turn_completed(), line);
            break;
        case v1::ServerEvent::kBackgroundTask: {
            const auto& task = event.background_task();
            line["type"] = "background_task";
            line["tool_use_id"] = task.tool_use_id();
            line["tool_name"] = task.tool_name();
            line["command"] = task.command();
            line["state"] = v1::BackgroundTaskEvent::State_Name(task.state());
            break;
        }
        case v1::ServerEvent::kSessionRewound:
            line["type"] = "session_rewound";
            line["truncated_to_seq"] = event.session_rewound().truncated_to_seq();
            line["active_last_seq"] = event.session_rewound().active_last_seq();
            break;
        case v1::ServerEvent::kSessionEnded:
            line["type"] = "session_ended";
            break;
        case v1::ServerEvent::kSessionIdle:
            // The server: nothing runs, nothing is queued or waiting to wake
            // the session -- where a `minimal run` that started detached work ends.
            line["type"] = "session_idle";
            break;
        case v1::ServerEvent::kResyncRequired: {
            // The scalars only: the snapshot is the client's internal
            // re-seed, too large for a line.
            const auto& resync = event.resync_required();
            line["type"] = "resync_required";
            line["reason"] = resync.reason();
            if (resync.has_turn_in_flight()) line["turn_in_flight"] = resync.turn_in_flight();
            line["running_turn_id"] = resync.running_turn_id();
            line["turns_completed"] = resync.turns_completed();
            break;
        }
        case v1::ServerEvent::kPromptResolved:
            line["type"] = "prompt_resolved";
            line["request_id"] = event.prompt_resolved().request_id();
            break;
        case v1::ServerEvent::kPluginPrompt:
            // The headless client answers these UNAVAILABLE (SessionClient);
            // the line records the prompt so a script's transcript shows why
            // the model reported that no one could answer.
            line["type"] = "plugin_prompt";
            line["request_id"] = event.plugin_prompt().request_id();
            line["kind"] = event.plugin_prompt().kind();
            line["payload_json"] = event.plugin_prompt().payload_json();
            break;
        case v1::ServerEvent::kTurnQueued:
            line["type"] = "turn_queued";
            line["turn_id"] = event.turn_queued().turn_id();
            line["text"] = event.turn_queued().text();
            line["steered"] = event.turn_queued().steered();
            if (!event.turn_queued().request_id().empty()) {
                line["request_id"] = event.turn_queued().request_id();
            }
            break;
        case v1::ServerEvent::kTurnCanceled:
            line["type"] = "turn_canceled";
            line["turn_id"] = event.turn_canceled().turn_id();
            line["removed"] = event.turn_canceled().removed();
            break;
        case v1::ServerEvent::kCompaction: {
            const auto& compaction = event.compaction();
            line["type"] = "compaction";
            line["trigger"] = compaction.trigger();
            line["at_seq"] = compaction.at_seq();
            line["boundary_seq"] = compaction.boundary_seq();
            line["folded_messages"] = compaction.folded_messages();
            line["tokens_before"] = compaction.tokens_before();
            line["tokens_after"] = compaction.tokens_after();
            line["reported_tokens_before"] = compaction.reported_tokens_before();
            line["summary"] = compaction.summary();
            line["skipped"] = compaction.skipped();
            if (!compaction.warning().empty()) line["warning"] = compaction.warning();
            break;
        }
        case v1::ServerEvent::kTurnStarted:
            line["type"] = "turn_started";
            line["turn_id"] = event.turn_started().turn_id();
            break;
        default:
            line["type"] = "event";
            break;
    }
    return line;
}

}  // namespace minimal::client
