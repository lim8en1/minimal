#pragma once

// Domain <-> wire conversion. Pure functions: no threading, no gRPC, no I/O.
//
// This layer exists because the two models are deliberately NOT the same shape.
// The proto is the client-facing contract (recursive content blocks, open enums,
// Struct-typed JSON); the domain types are what the agent loop and providers are
// written against (closed variants, a flat tool-result content type, real JSON).
// Mapping them in one file means the mismatches are enumerated in one place
// instead of rediscovered at each call site.
//
// Direction matters for trust. domain -> proto is total: every domain value has
// a wire counterpart, and the switches below have no `default:` so adding an
// enumerator without a mapping is a compile error. proto -> domain is only
// what a client sends (permission answers, run modes, command args): the
// input came off a socket, so it degrades rather than asserting -- an
// unspecified run mode yields nullopt. Messages and content blocks have no
// production inverse (see below).

#include <optional>
#include <string>

#include <google/protobuf/struct.pb.h>
#include <nlohmann/json.hpp>

#include "minimal/agent/session_event.hpp"
#include "minimal/llm/chat.hpp"
#include "minimal/llm/message.hpp"
#include "minimal/llm/provider.hpp"
#include "minimal/commands/command.hpp"
#include "minimal/llm/stream_event.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/session/stored_message.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/v1/common.pb.h"
#include "minimal/v1/session_service.pb.h"

namespace minimal::rpc {

// JSON <-> google.protobuf.Struct: minimal/proto/struct_json.hpp.

// --- Enums -------------------------------------------------------------------

v1::StopReason ToProto(llm::StopReason value);

v1::Role ToProto(llm::Role value);

v1::LlmErrorCategory ToProto(llm::LlmErrorCategory value);

v1::PermissionDecision ToProto(tools::PermissionDecision value);
tools::PermissionDecision FromProto(v1::PermissionDecision value);

v1::PermissionRunMode ToProto(tools::PermissionRunMode value);
// nullopt for UNSPECIFIED, which means "use settings.json
// permissions.default_run_mode".
// Returning the fallback here instead would hide the distinction from the one
// caller that has the config to resolve it.
std::optional<tools::PermissionRunMode> FromProto(v1::PermissionRunMode value);

// --- Messages and content blocks ---------------------------------------------
//
// ToProto only for the domain types that are generated server-side. The
// inverses (proto -> llm::Message and friends) have no production caller; the
// tests keep them in tests/support/proto_inverse.hpp to prove the forward
// direction is lossless -- for what a client is shown. A thinking block's
// `producer` and `provider_data` are the server's replay state (which model
// gets the reasoning back, and a platform's opaque record of it), persisted by
// the session store and deliberately kept off the client wire; the client sees
// only `redacted`, that a block with no text still holds such a record.

v1::Usage ToProto(const llm::Usage& value);

v1::ContentBlock ToProto(const llm::ContentBlock& block);

v1::Message ToProto(const llm::Message& message);

// --- Stream events -----------------------------------------------------------

v1::StreamEvent ToProto(const llm::StreamEvent& event);

// --- Errors ------------------------------------------------------------------

v1::ErrorEvent ToProto(const llm::LlmError& error);

// --- Session events ------------------------------------------------------------
//
// The one entry point through which agent::SessionEvent ever becomes a wire
// message. `session_id` is threaded in rather than carried on the domain
// event, matching every other agent-side payload (SessionObserver's
// SessionInfo does the same) -- ServerEvent.session_id is a transport
// concern the domain type has no reason to know about.

v1::ServerEvent ToProto(const std::string& session_id, const agent::SessionEvent& event);

// --- Permission round-trip ---------------------------------------------------

// Fills tool_name/plugin/summary/reason, and the disclosure's grants,
// `complete` flag and `preview`. The tool's input is not sent: the summary and
// preview are what the human judges. `request_id` is the caller's to set: it
// is minted by WirePrompt, which correlates it through PendingRequests.
v1::PermissionRequest ToProto(const tools::PermissionRequest& request);


// --- Stored transcript (scrollback) ------------------------------------------
//
// One-way by design. These types come out of SQLite and go to the client; there
// is no wire path that writes them, so a FromProto would be an unused inverse
// that could drift without anything noticing.

v1::StoredMessage ToProto(const session::StoredMessage& stored);
v1::CompactionEvent ToProto(const session::CompactionRecord& record);
v1::SessionSummary ToProto(const session::SessionSummary& summary);
// Liveness (live_count) and the derived fields are the service's to fill.
v1::GroupSummary ToProto(const session::GroupRecord& group);

// CommandArgs: already structured on the wire, so this is a straight copy rather
// than a parse. Splitting a command line is the CLIENT's job -- it is the side
// that has the raw text a human typed, and the proto carries the result.
commands::CommandArgs FromProto(const v1::CommandArgs& args);

// Fills status/message/display/view_hint; `request_id` is the caller's to set
// (the stream path echoes the invocation's, the sessionless unary leaves it
// empty -- a synchronous response needs no correlation).
void FillProto(v1::CommandResult& out, const commands::CommandResult& result);

}  // namespace minimal::rpc
