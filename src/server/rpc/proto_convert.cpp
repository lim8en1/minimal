#include "minimal/rpc/proto_convert.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <variant>

#include "minimal/common/logger.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/proto/struct_json.hpp"

namespace minimal::rpc {
namespace {

// Every free-text field below goes through this -- identifiers too (a tool
// name or id is whatever a model or a command's frontmatter said): a proto3
// `string` holding
// ill-formed UTF-8 makes the peer's parse reject the WHOLE message, and the
// text comes from places no one validated -- subprocess output, provider error
// bodies, plugin messages, a tool's display JSON.
std::string Clean(std::string_view text) { return common::ScrubUtf8(text); }

// Makes the terminal `else` of an if-constexpr chain a COMPILE ERROR rather than
// a silent no-op. Dependent on T so it only fires when that branch is actually
// instantiated.
template <typename>
constexpr bool kAlwaysFalse = false;

}  // namespace

// --- Enums -------------------------------------------------------------------
//
// The domain -> proto switches deliberately carry no `default:`. -Wswitch (on
// via -Wall) then turns "added an enumerator, forgot the mapping" into a compile
// error rather than a silent UNSPECIFIED on the wire.

v1::StopReason ToProto(llm::StopReason value) {
    switch (value) {
        case llm::StopReason::EndTurn:       return v1::STOP_REASON_END_TURN;
        case llm::StopReason::ToolUse:       return v1::STOP_REASON_TOOL_USE;
        case llm::StopReason::MaxTokens:     return v1::STOP_REASON_MAX_TOKENS;
        case llm::StopReason::StopSequence:  return v1::STOP_REASON_STOP_SEQUENCE;
        case llm::StopReason::ContentFilter: return v1::STOP_REASON_CONTENT_FILTER;
        case llm::StopReason::Refusal:       return v1::STOP_REASON_REFUSAL;
        case llm::StopReason::Cancelled:     return v1::STOP_REASON_CANCELLED;
        case llm::StopReason::Paused:        return v1::STOP_REASON_PAUSED;
        case llm::StopReason::Rejected:      return v1::STOP_REASON_REJECTED;
        case llm::StopReason::Guarded:       return v1::STOP_REASON_GUARDED;
        case llm::StopReason::Unknown:       return v1::STOP_REASON_UNSPECIFIED;
    }
    return v1::STOP_REASON_UNSPECIFIED;
}

v1::Role ToProto(llm::Role value) {
    switch (value) {
        case llm::Role::User:      return v1::ROLE_USER;
        case llm::Role::Assistant: return v1::ROLE_ASSISTANT;
    }
    return v1::ROLE_UNSPECIFIED;
}

v1::LlmErrorCategory ToProto(llm::LlmErrorCategory value) {
    switch (value) {
        case llm::LlmErrorCategory::Transport:   return v1::LLM_ERROR_CATEGORY_TRANSPORT;
        case llm::LlmErrorCategory::RateLimit:   return v1::LLM_ERROR_CATEGORY_RATE_LIMIT;
        case llm::LlmErrorCategory::ServerError: return v1::LLM_ERROR_CATEGORY_SERVER_ERROR;
        case llm::LlmErrorCategory::AuthError:   return v1::LLM_ERROR_CATEGORY_AUTH_ERROR;
        case llm::LlmErrorCategory::RequestError: return v1::LLM_ERROR_CATEGORY_REQUEST_ERROR;
        case llm::LlmErrorCategory::ParseError:  return v1::LLM_ERROR_CATEGORY_PARSE_ERROR;
        case llm::LlmErrorCategory::ModelUnavailable:
            return v1::LLM_ERROR_CATEGORY_MODEL_UNAVAILABLE;
    }
    return v1::LLM_ERROR_CATEGORY_UNSPECIFIED;
}

v1::PermissionDecision ToProto(tools::PermissionDecision value) {
    switch (value) {
        case tools::PermissionDecision::Allow: return v1::PERMISSION_DECISION_ALLOW;
        case tools::PermissionDecision::Deny:  return v1::PERMISSION_DECISION_DENY;
    }
    return v1::PERMISSION_DECISION_DENY;
}

tools::PermissionDecision FromProto(v1::PermissionDecision value) {
    // Only an explicit ALLOW allows. UNSPECIFIED -- a client that answered with a
    // default-constructed message -- denies, because the request is the model
    // asking to act and silence is not consent.
    return value == v1::PERMISSION_DECISION_ALLOW ? tools::PermissionDecision::Allow
                                                  : tools::PermissionDecision::Deny;
}

v1::PermissionRunMode ToProto(tools::PermissionRunMode value) {
    switch (value) {
        case tools::PermissionRunMode::AllowOnly: return v1::PERMISSION_RUN_MODE_ALLOW_ONLY;
        case tools::PermissionRunMode::Normal:    return v1::PERMISSION_RUN_MODE_NORMAL;
        case tools::PermissionRunMode::Bypass:    return v1::PERMISSION_RUN_MODE_BYPASS;
    }
    return v1::PERMISSION_RUN_MODE_UNSPECIFIED;
}

std::optional<tools::PermissionRunMode> FromProto(v1::PermissionRunMode value) {
    switch (value) {
        case v1::PERMISSION_RUN_MODE_ALLOW_ONLY: return tools::PermissionRunMode::AllowOnly;
        case v1::PERMISSION_RUN_MODE_NORMAL:     return tools::PermissionRunMode::Normal;
        case v1::PERMISSION_RUN_MODE_BYPASS:     return tools::PermissionRunMode::Bypass;
        default:                                 return std::nullopt;
    }
}

// --- Messages and content blocks ---------------------------------------------

v1::Usage ToProto(const llm::Usage& value) {
    v1::Usage out;
    out.set_input_tokens(value.input_tokens);
    out.set_output_tokens(value.output_tokens);
    out.set_cache_read_input_tokens(value.cache_read_input_tokens);
    out.set_cache_creation_input_tokens(value.cache_creation_input_tokens);
    return out;
}

v1::ContentBlock ToProto(const llm::ContentBlock& block) {
    v1::ContentBlock out;
    // Dispatched by alternative type, never by variant index: the domain variant
    // and the proto oneof are declared in different orders, so index arithmetic
    // would compile and silently mislabel every block.
    std::visit(
        [&out](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, llm::TextBlock>) {
                out.mutable_text()->set_text(Clean(value.text));
            } else if constexpr (std::is_same_v<T, llm::ThinkingBlock>) {
                auto* thinking = out.mutable_thinking();
                thinking->set_text(Clean(value.text));
                // producer / provider_data: server-side replay state, not a
                // client's to see (proto_convert.hpp). Only the fact that the
                // platform kept reasoning it showed no text of crosses -- an
                // empty record keeps nothing, so it is no such fact.
                thinking->set_redacted(value.text.empty() && value.provider_data.has_value() &&
                                       !value.provider_data->empty());
            } else if constexpr (std::is_same_v<T, llm::ToolUseBlock>) {
                auto* tool_use = out.mutable_tool_use();
                tool_use->set_id(Clean(value.id));
                tool_use->set_name(Clean(value.name));
                *tool_use->mutable_input() = proto::JsonToStruct(value.input);
            } else if constexpr (std::is_same_v<T, llm::ToolResultBlock>) {
                auto* result = out.mutable_tool_result();
                result->set_tool_use_id(Clean(value.tool_use_id));
                result->set_is_error(value.is_error);
                for (const auto& inner : value.content) {
                    // ToolResultContentBlock is variant<TextBlock> today, so this
                    // visit has one arm; it is a visit rather than a get<> so that
                    // widening it stays a compile error here.
                    std::visit(
                        [result](const llm::TextBlock& text) {
                            result->add_content()->mutable_text()->set_text(Clean(text.text));
                        },
                        inner);
                }
                if (!value.display.is_null()) {
                    result->set_display_json(value.display.dump(
                        -1, ' ', false, nlohmann::json::error_handler_t::replace));
                }
                if (!value.summary.empty()) result->set_summary(Clean(value.summary));
            } else {
                // THE TOTALITY GUARANTEE THE HEADER CLAIMS, made real. The enum
                // switches get it from -Wswitch; this chain had no terminal
                // else, so adding a ContentBlock alternative compiled silently,
                // serialized as BLOCK_NOT_SET, and was then DROPPED by the
                // reverse direction -- silently deleted transcript content,
                // which is exactly what the header says cannot happen.
                static_assert(kAlwaysFalse<T>, "ToProto: unhandled ContentBlock alternative");
            }
        },
        block);
    return out;
}

v1::Message ToProto(const llm::Message& message) {
    v1::Message out;
    out.set_role(ToProto(message.role));
    for (const auto& block : message.content) {
        *out.add_content() = ToProto(block);
    }
    return out;
}

// --- Stream events -----------------------------------------------------------

v1::StreamEvent ToProto(const llm::StreamEvent& event) {
    v1::StreamEvent out;
    std::visit(
        [&out](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, llm::MessageStartEvent>) {
                auto* start = out.mutable_message_start();
                start->set_id(Clean(value.id));
                start->set_model(Clean(value.model));
            } else if constexpr (std::is_same_v<T, llm::TextDeltaEvent>) {
                auto* delta = out.mutable_text_delta();
                delta->set_block_index(value.block_index);
                delta->set_text(Clean(value.text));
            } else if constexpr (std::is_same_v<T, llm::ToolUseStartEvent>) {
                auto* start = out.mutable_tool_use_start();
                start->set_block_index(value.block_index);
                start->set_id(Clean(value.id));
                start->set_name(Clean(value.name));
            } else if constexpr (std::is_same_v<T, llm::ToolUseInputDeltaEvent>) {
                auto* delta = out.mutable_tool_use_input_delta();
                delta->set_block_index(value.block_index);
                delta->set_partial_json(Clean(value.partial_json));
            } else if constexpr (std::is_same_v<T, llm::ThinkingDeltaEvent>) {
                auto* delta = out.mutable_thinking_delta();
                delta->set_block_index(value.block_index);
                delta->set_text(Clean(value.text));
            } else if constexpr (std::is_same_v<T, llm::ContentBlockStopEvent>) {
                out.mutable_content_block_stop()->set_block_index(value.block_index);
            } else if constexpr (std::is_same_v<T, llm::MessageDeltaEvent>) {
                out.mutable_message_delta()->set_stop_reason(ToProto(value.stop_reason));
            } else if constexpr (std::is_same_v<T, llm::UsageEvent>) {
                *out.mutable_usage()->mutable_usage() = ToProto(value.usage);
            } else if constexpr (std::is_same_v<T, llm::MessageStopEvent>) {
                out.mutable_message_stop();
            } else {
                // Same guarantee as the ContentBlock visit above: a new
                // StreamEvent alternative must not compile into EVENT_NOT_SET.
                static_assert(kAlwaysFalse<T>, "ToProto: unhandled StreamEvent alternative");
            }
        },
        event);
    return out;
}

// --- Errors ------------------------------------------------------------------

v1::ErrorEvent ToProto(const llm::LlmError& error) {
    v1::ErrorEvent out;
    out.set_category(ToProto(error.category()));
    out.set_message(Clean(error.what()));
    if (error.http_status()) out.set_http_status(*error.http_status());
    // Sent rather than left for the client to re-derive from the category: the
    // retry rule is the server's, and duplicating it client-side is how the two
    // drift apart.
    out.set_is_retryable(error.is_retryable());
    return out;
}

// --- Session events ------------------------------------------------------------

v1::ServerEvent ToProto(const std::string& session_id, const agent::SessionEvent& event) {
    v1::ServerEvent out;
    out.set_session_id(session_id);
    std::visit(
        [&out](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, llm::StreamEvent>) {
                *out.mutable_stream_event() = ToProto(value);
            } else if constexpr (std::is_same_v<T, agent::ToolLifecycleEvent>) {
                auto* execution = out.mutable_tool_execution();
                execution->set_tool_use_id(Clean(value.tool_use_id));
                execution->set_tool_name(Clean(value.tool_name));
                *execution->mutable_input() = proto::JsonToStruct(value.input);
                execution->set_summary(Clean(value.summary));
                execution->set_started(value.started);
                if (value.started) execution->set_backgroundable(value.backgroundable);
                if (!value.started) {
                    execution->set_is_error(value.is_error);
                    execution->set_duration_ms(value.duration.count());
                }
                execution->set_started_at_unix_ms(value.started_at_unix_ms);
                execution->set_command_request_id(Clean(value.command_request_id));
            } else if constexpr (std::is_same_v<T, tools::BackgroundTaskEvent>) {
                auto* message = out.mutable_background_task();
                message->set_tool_use_id(Clean(value.tool_use_id));
                message->set_tool_name(Clean(value.tool_name));
                message->set_command(Clean(value.command));
                switch (value.state) {
                    case tools::BackgroundTaskEvent::State::kStarted:
                        message->set_state(v1::BackgroundTaskEvent::STARTED);
                        break;
                    case tools::BackgroundTaskEvent::State::kCompleted:
                        message->set_state(v1::BackgroundTaskEvent::COMPLETED);
                        break;
                    case tools::BackgroundTaskEvent::State::kFailed:
                        message->set_state(v1::BackgroundTaskEvent::FAILED);
                        break;
                    case tools::BackgroundTaskEvent::State::kTimedOut:
                        message->set_state(v1::BackgroundTaskEvent::TIMED_OUT);
                        break;
                    case tools::BackgroundTaskEvent::State::kKilled:
                        message->set_state(v1::BackgroundTaskEvent::KILLED);
                        break;
                }
            } else if constexpr (std::is_same_v<T, llm::LlmError>) {
                *out.mutable_error() = ToProto(value);
            } else if constexpr (std::is_same_v<T, agent::SessionCommandResult>) {
                auto* result = out.mutable_command_result();
                result->set_request_id(Clean(value.request_id));
                FillProto(*result, value.result);
            } else if constexpr (std::is_same_v<T, agent::ToolOutputDelta>) {
                auto* delta = out.mutable_tool_output_delta();
                delta->set_tool_use_id(Clean(value.tool_use_id));
                delta->set_chunk(Clean(value.chunk));
            } else if constexpr (std::is_same_v<T, agent::SessionLaunched>) {
                auto* launched = out.mutable_session_launched();
                launched->set_session_id(value.session_id);
                launched->set_launched_by_session_id(value.launched_by_session_id);
                launched->set_root_session_id(value.root_session_id);
                launched->set_depth(value.depth);
                launched->set_title(Clean(value.title));
                launched->set_agent_preset(Clean(value.agent_preset));
                launched->set_owned(value.owned);
                launched->set_focus(value.focus);
                launched->set_generation(value.generation);
            } else if constexpr (std::is_same_v<T, agent::SessionLaunchEnded>) {
                auto* ended = out.mutable_session_launch_ended();
                ended->set_session_id(value.session_id);
                ended->set_launched_by_session_id(value.launched_by_session_id);
                ended->set_root_session_id(value.root_session_id);
                ended->set_stop_reason(ToProto(value.stop_reason));
                ended->set_session_ended(value.session_ended);
                ended->set_generation(value.generation);
            } else if constexpr (std::is_same_v<T, agent::SessionMetadataChanged>) {
                auto* metadata = out.mutable_session_metadata();
                metadata->set_session_id(out.session_id());
                metadata->set_name(Clean(value.name));
                // `partial` mirrors today's two name-only emission sites
                // (SetName, EmitDefaultNameIfComputed): the other fields are left
                // at their proto default rather than sent as zero values that
                // could be mistaken for an authoritative update. PAUSED is the
                // exception -- both partial sites now fill it in (a bool has no
                // "absent" encoding), so it is set unconditionally and every
                // metadata event is wire-authoritative for it.
                metadata->set_paused(value.paused);
                if (value.retention) {
                    metadata->set_retention_class(Clean(value.retention->retention_class));
                    metadata->set_retention_source(Clean(value.retention->source));
                    metadata->set_retention_seconds(value.retention->seconds);
                    metadata->set_retention_unknown(value.retention->unknown);
                }
                if (!value.partial) {
                    metadata->set_agent_preset(Clean(value.agent_preset));
                    metadata->set_agent_preset_display_name(Clean(value.agent_preset_name));
                    metadata->set_model(Clean(value.model));
                    metadata->set_permission_mode(Clean(value.permission_mode));
                    metadata->set_context_window_tokens(value.context_window_tokens);
                }
            } else if constexpr (std::is_same_v<T, agent::SessionEnded>) {
                out.mutable_session_ended();
            } else if constexpr (std::is_same_v<T, agent::SessionIdle>) {
                out.mutable_session_idle();
            } else if constexpr (std::is_same_v<T, agent::SessionRewound>) {
                auto* rewound = out.mutable_session_rewound();
                rewound->set_truncated_to_seq(value.truncated_to_seq);
                rewound->set_active_last_seq(value.active_last_seq);
            } else if constexpr (std::is_same_v<T, agent::TurnCompleted>) {
                auto* completed = out.mutable_turn_completed();
                completed->set_stop_reason(ToProto(value.stop_reason));
                *completed->mutable_usage() = ToProto(value.usage);
                completed->set_hit_max_turns(value.hit_max_turns);
                completed->set_usage_estimated(value.usage_estimated);
                // Tool-supplied text: an invalid byte would drop the turn's
                // terminator itself, the one event a client must not lose.
                completed->set_result_json(Clean(value.result_json));
                completed->set_result_failure(Clean(value.result_failure));
                completed->set_stop_plugin(Clean(value.stop_plugin));
                completed->set_stop_code(value.stop_code);
                completed->set_fallback_model(Clean(value.fallback_model));
            } else if constexpr (std::is_same_v<T, agent::SessionNotice>) {
                auto* notice = out.mutable_notice();
                notice->set_message(Clean(value.message));
                if (value.retry) {
                    auto* retry = notice->mutable_retry();
                    auto* error = retry->mutable_error();
                    error->set_category(ToProto(value.retry->category));
                    error->set_message(Clean(value.retry->message));
                    if (value.retry->http_status) error->set_http_status(*value.retry->http_status);
                    error->set_is_retryable(true);
                    retry->set_attempt(value.retry->attempt);
                    retry->set_max_retries(value.retry->max_retries);
                    retry->set_delay_ms(value.retry->delay.count());
                }
                if (value.fallback) {
                    auto* fallback = notice->mutable_fallback();
                    auto* error = fallback->mutable_error();
                    error->set_category(ToProto(value.fallback->category));
                    error->set_message(Clean(value.fallback->message));
                    if (value.fallback->http_status) {
                        error->set_http_status(*value.fallback->http_status);
                    }
                    error->set_is_retryable(
                        llm::LlmError(value.fallback->category, "").is_retryable());
                    fallback->set_from_model(Clean(value.fallback->from_model));
                    fallback->set_to_model(Clean(value.fallback->to_model));
                    fallback->set_index(value.fallback->index);
                    fallback->set_count(value.fallback->count);
                }
            } else if constexpr (std::is_same_v<T, agent::SessionError>) {
                auto* error = out.mutable_error();
                error->set_category(v1::LLM_ERROR_CATEGORY_UNSPECIFIED);
                error->set_message(Clean(value.message));
                error->set_is_retryable(false);
                error->set_plugin(Clean(value.stop_plugin));
                error->set_code(value.stop_code);
                error->set_request_id(Clean(value.request_id));
            } else if constexpr (std::is_same_v<T, agent::TurnQueued>) {
                auto* queued = out.mutable_turn_queued();
                queued->set_turn_id(value.turn_id);
                queued->set_text(Clean(value.text));
                queued->set_steered(value.steered);
                queued->set_request_id(Clean(value.request_id));
            } else if constexpr (std::is_same_v<T, agent::TurnStarted>) {
                out.mutable_turn_started()->set_turn_id(value.turn_id);
            } else if constexpr (std::is_same_v<T, agent::TurnCanceled>) {
                auto* canceled = out.mutable_turn_canceled();
                canceled->set_turn_id(value.turn_id);
                canceled->set_removed(value.removed);
            } else if constexpr (std::is_same_v<T, agent::CompactionEvent>) {
                auto* compaction = out.mutable_compaction();
                compaction->set_at_seq(value.at_seq);
                compaction->set_boundary_seq(value.boundary_seq);
                compaction->set_folded_messages(value.folded_messages);
                compaction->set_tokens_before(value.tokens_before);
                compaction->set_tokens_after(value.tokens_after);
                compaction->set_reported_tokens_before(value.reported_tokens_before);
                compaction->set_summary(Clean(value.summary_text));
                compaction->set_trigger(value.trigger);
                compaction->set_created_at_unix_ms(value.created_at_unix_ms);
                compaction->set_warning(Clean(value.warning));
                compaction->set_skipped(value.skipped);
            } else {
                // Same guarantee as every other domain->wire visit in this file: a
                // new SessionEvent alternative must not compile into PAYLOAD_NOT_SET.
                static_assert(kAlwaysFalse<T>, "ToProto: unhandled SessionEvent alternative");
            }
        },
        event);
    return out;
}

// --- Permission round-trip ---------------------------------------------------

v1::PermissionRequest ToProto(const tools::PermissionRequest& request) {
    v1::PermissionRequest out;
    out.set_tool_name(Clean(request.tool_name));
    out.set_plugin(Clean(request.plugin));
    // The disclosure's summary is the prompt line when there is one; the bare
    // tool name is the default Disclose() produces for a tool that has not opted
    // in, and is what request.summary already carries.
    out.set_summary(Clean(request.disclosure.summary.empty() ? request.summary
                                                             : request.disclosure.summary));
    // The wire's contract: an incomplete disclosure offers no grant (none
    // can be satisfied), whatever a tool's Disclose() put beside it.
    for (const auto& offer : request.disclosure.grants) {
        if (!request.disclosure.complete) break;
        auto* grant = out.add_grants();
        // Keys embed resolved paths, which need not be UTF-8. The checker
        // matches the scrubbed spelling a client echoes back (see
        // WirePermissionChecker::check).
        grant->set_key(Clean(offer.key));
        grant->set_label(Clean(offer.label));
    }
    out.set_complete(request.disclosure.complete);
    out.set_reason(Clean(request.reason));
    out.set_preview(Clean(request.disclosure.preview));
    return out;
}

v1::CompactionEvent ToProto(const session::CompactionRecord& record) {
    v1::CompactionEvent out;
    out.set_at_seq(record.at_seq);
    out.set_boundary_seq(record.boundary_seq);
    out.set_folded_messages(record.meta.folded_messages);
    out.set_tokens_before(record.meta.tokens_before);
    out.set_tokens_after(record.meta.tokens_after);
    out.set_reported_tokens_before(record.meta.reported_tokens_before);
    out.set_summary(Clean(llm::TextOf(record.summary.content)));
    out.set_trigger(record.meta.trigger);
    out.set_created_at_unix_ms(record.created_at_unix_ms);
    out.set_warning(Clean(record.meta.warning));
    out.set_skipped(record.meta.skipped);
    return out;
}

v1::StoredMessage ToProto(const session::StoredMessage& stored) {
    v1::StoredMessage out;
    out.set_seq(stored.seq);
    *out.mutable_message() = ToProto(stored.message);
    out.set_token_count(stored.token_count);
    out.set_created_at_unix_ms(stored.created_at_unix_ms);
    out.set_agent_preset(Clean(stored.attribution.agent_preset));
    out.set_model(Clean(stored.attribution.model));
    out.set_sent_by_session_id(Clean(stored.attribution.sent_by));
    return out;
}

v1::SessionSummary ToProto(const session::SessionSummary& summary) {
    v1::SessionSummary out;
    out.set_session_id(summary.session_id);
    // Absent rather than empty in the domain type; the proto has no optional
    // here because "" is already the unambiguous "tops its own unit".
    out.set_root_session_id(summary.root_session_id.value_or(""));
    out.set_depth(summary.depth);
    // A project root need not be UTF-8; one such row must not make the whole
    // ListSessions response unparsable.
    out.set_name(Clean(summary.name));
    out.set_project_root(Clean(summary.project_root));
    out.set_agent_preset(Clean(summary.agent_preset));
    out.set_created_at_unix_ms(summary.created_at_unix_ms);
    out.set_updated_at_unix_ms(summary.updated_at_unix_ms);
    out.set_message_count(summary.message_count);
    out.set_forked_from_session_id(summary.forked_from_session_id);
    out.set_model(Clean(summary.model.value_or("")));
    out.set_launched_by_session_id(summary.launched_by_session_id.value_or(""));
    out.set_origin(summary.origin);
    out.set_retention_class(Clean(summary.retention_class.value_or("")));
    out.set_retention_source(Clean(summary.retention_source));
    out.set_pruned_at_unix_ms(summary.pruned_at_unix_ms.value_or(0));
    out.set_child_count(summary.child_count);
    out.set_launched_count(summary.launched_count);
    auto* outcome = out.mutable_outcome();
    outcome->set_stop_reason(summary.last_stop_reason);
    outcome->set_failure(Clean(summary.last_failure));
    outcome->set_result_json(Clean(summary.last_result_json));
    outcome->set_turn_count(summary.turn_count);
    out.set_group_id(summary.group_id.value_or(""));
    out.set_group_name(Clean(summary.group_name));
    out.set_group_project_root(Clean(summary.group_project_root));
    out.set_group_title(Clean(summary.group_title));
    return out;
}

v1::GroupSummary ToProto(const session::GroupRecord& group) {
    v1::GroupSummary out;
    out.set_group_id(group.group_id);
    out.set_name(Clean(group.name));
    out.set_project_root(Clean(group.project_root));
    out.set_tool(Clean(group.tool));
    out.set_status(group.status);
    out.set_output_path(Clean(group.output_path));
    out.set_retention_class(Clean(group.retention_class.value_or("")));
    out.set_launched_by_session_id(group.launched_by_session_id.value_or(""));
    out.set_created_at_unix_ms(group.created_at_unix_ms);
    out.set_last_activity_unix_ms(group.last_activity_unix_ms);
    out.set_member_count(group.member_count);
    out.set_failed_count(group.failed_count);
    out.set_deleted_at_unix_ms(group.deleted_at_unix_ms.value_or(0));
    out.set_title(Clean(group.title));
    out.set_title_source(group.title_source);
    if (group.plugin_options.is_object()) {
        for (const auto& [plugin, options] : group.plugin_options.items()) {
            // Scrubbed like every stored string: an ill-formed key would make
            // the peer reject the whole response.
            (*out.mutable_plugin_options())[Clean(plugin)] =
                options.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }
    }
    return out;
}

commands::CommandArgs FromProto(const v1::CommandArgs& args) {
    commands::CommandArgs out;
    out.positional.assign(args.positional().begin(), args.positional().end());
    out.raw = args.raw();
    return out;
}

void FillProto(v1::CommandResult& out, const commands::CommandResult& value) {
    switch (value.status) {
        case commands::CommandResult::Status::kOk:
            out.set_status(v1::COMMAND_STATUS_OK);
            break;
        case commands::CommandResult::Status::kError:
            out.set_status(v1::COMMAND_STATUS_ERROR);
            break;
        case commands::CommandResult::Status::kCancelled:
            out.set_status(v1::COMMAND_STATUS_CANCELLED);
            break;
    }
    out.set_message(Clean(value.message));
    // A switch, so a new CommandDisplay is a -Wswitch warning here rather
    // than a silent STATUS on the wire.
    switch (value.display) {
        case commands::CommandDisplay::kStatus:
            out.set_display(v1::COMMAND_DISPLAY_STATUS);
            break;
        case commands::CommandDisplay::kView:
            out.set_display(v1::COMMAND_DISPLAY_VIEW);
            break;
        case commands::CommandDisplay::kSilent:
            out.set_display(v1::COMMAND_DISPLAY_SILENT);
            break;
    }
    out.set_view_hint(Clean(value.view_hint));
    out.set_submitted_turn(value.submitted_turn);
}

}  // namespace minimal::rpc
