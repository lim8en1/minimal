// minimal/v1/fwd.hpp is hand-written beside the generated bindings: this TU
// includes both, so a declaration that no longer matches the .proto (a renamed
// message, an enum's underlying type, a renumbered default) fails the build.

#include <type_traits>

#include <catch2/catch_test_macros.hpp>

#include "minimal/v1/fwd.hpp"
#include "minimal/v1/common.pb.h"
#include "minimal/v1/session_service.pb.h"

namespace v1 = minimal::v1;

// sizeof needs the complete type: a name fwd.hpp declares that protoc no
// longer generates stays incomplete and fails here.
static_assert(sizeof(v1::AgentPresetSummary) > 0);
static_assert(sizeof(v1::BackgroundTaskEvent) > 0);
static_assert(sizeof(v1::ClientEvent) > 0);
static_assert(sizeof(v1::CommandResult) > 0);
static_assert(sizeof(v1::CompactionEvent) > 0);
static_assert(sizeof(v1::ErrorEvent) > 0);
static_assert(sizeof(v1::GetMessagesResponse) > 0);
static_assert(sizeof(v1::GrantOffer) > 0);
static_assert(sizeof(v1::GroupSummary) > 0);
static_assert(sizeof(v1::ListAgentPresetsResponse) > 0);
static_assert(sizeof(v1::ListCommandsResponse) > 0);
static_assert(sizeof(v1::ListGroupsResponse) > 0);
static_assert(sizeof(v1::ListModelsResponse) > 0);
static_assert(sizeof(v1::ListRetentionClassesResponse) > 0);
static_assert(sizeof(v1::ListSessionsResponse) > 0);
static_assert(sizeof(v1::ModelSummary) > 0);
static_assert(sizeof(v1::ServerEvent) > 0);
static_assert(sizeof(v1::ServerInfo) > 0);
static_assert(sizeof(v1::SessionMetadataEvent) > 0);
static_assert(sizeof(v1::SessionSummary) > 0);
static_assert(sizeof(v1::StoredMessage) > 0);
static_assert(sizeof(v1::SessionLaunchedEvent) > 0);
static_assert(sizeof(v1::SessionLaunchEndedEvent) > 0);
static_assert(sizeof(v1::ToolExecutionEvent) > 0);
static_assert(sizeof(v1::TurnCompletedEvent) > 0);
static_assert(sizeof(v1::Usage) > 0);
static_assert(sizeof(v1::UsageEvent) > 0);

// An opaque redeclaration with another underlying type does not compile, but
// one protoc no longer generates would stand on its own (an opaque enum is a
// complete type). <Enum>_MIN exists only for a generated enum, and has its type.
template <typename Enum, typename Min>
inline constexpr bool kGenerated = std::is_same_v<std::remove_cv_t<Min>, Enum>;
static_assert(kGenerated<v1::CommandDisplay, decltype(v1::CommandDisplay_MIN)>);
static_assert(kGenerated<v1::PermissionDecision, decltype(v1::PermissionDecision_MIN)>);
static_assert(kGenerated<v1::PermissionRunMode, decltype(v1::PermissionRunMode_MIN)>);
static_assert(kGenerated<v1::PromptOutcome, decltype(v1::PromptOutcome_MIN)>);
static_assert(kGenerated<v1::SessionLiveState, decltype(v1::SessionLiveState_MIN)>);
static_assert(kGenerated<v1::SessionOutcome, decltype(v1::SessionOutcome_MIN)>);

// The spelled-out defaults: the right enum, and the right enumerator.
static_assert(std::is_same_v<decltype(v1::kPromptOutcomeDismissed), const v1::PromptOutcome>);
static_assert(std::is_same_v<decltype(v1::kCommandDisplayStatus), const v1::CommandDisplay>);
static_assert(v1::kPromptOutcomeDismissed == v1::PROMPT_OUTCOME_DISMISSED);
static_assert(v1::kCommandDisplayStatus == v1::COMMAND_DISPLAY_STATUS);

TEST_CASE("fwd.hpp matches the generated bindings", "[proto_fwd]") {
    // The checks are the static_asserts above; this case only names the tag.
    SUCCEED();
}
