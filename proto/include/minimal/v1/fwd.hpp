#pragma once

// Forward declarations of the generated wire types that headers name only by
// reference, in containers, or as return types: a header that includes this
// instead of session_service.pb.h (about 46k lines with common.pb.h) no longer
// recompiles with every .proto change. A .cpp that builds, reads or destroys
// one of these values includes the generated header itself.
//
// Hand-written, so it can drift from the .proto: proto_fwd_test includes both
// and fails to compile when a name here no longer matches a generated one.

namespace minimal::v1 {

// Messages.
class AgentPresetSummary;
class BackgroundTaskEvent;
class ClientEvent;
class CommandResult;
class CompactionEvent;
class ErrorEvent;
class GetMessagesResponse;
class GrantOffer;
class GroupSummary;
class ListAgentPresetsResponse;
class ListCommandsResponse;
class ListGroupsResponse;
class ListModelsResponse;
class ListRetentionClassesResponse;
class ListSessionsResponse;
class ModelSummary;
class ServerEvent;
class ServerInfo;
class SessionMetadataEvent;
class SessionSummary;
class StoredMessage;
class SessionLaunchedEvent;
class SessionLaunchEndedEvent;
class ToolExecutionEvent;
class TurnCompletedEvent;
class Usage;
class UsageEvent;

// Enums, opaque: protobuf declares them `enum X : int` too.
enum CommandDisplay : int;
enum PermissionDecision : int;
enum PermissionRunMode : int;
enum PromptOutcome : int;
enum SessionLiveState : int;
enum SessionOutcome : int;

// The enumerators SDK structs default-initialise with. An opaque enum has no
// enumerators, so these spell the .proto's values; proto_fwd_test checks each
// against the generated enumerator.
inline constexpr PromptOutcome kPromptOutcomeDismissed = static_cast<PromptOutcome>(2);  // NOLINT(readability-magic-numbers): PROMPT_OUTCOME_DISMISSED in session_service.proto
inline constexpr CommandDisplay kCommandDisplayStatus = static_cast<CommandDisplay>(1);  // NOLINT(readability-magic-numbers): COMMAND_DISPLAY_STATUS in session_service.proto

}  // namespace minimal::v1
