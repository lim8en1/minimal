#pragma once

// The `message_session` tool: send one signal to another same-server session
// -- by id, or "parent" for the session that spawned the caller.
//
// The FIRST consumer of the core.signals service (signal_service.hpp), and
// the bundled demonstration of the plugin-producer shape: core owns the
// router, the subscriptions, and the injection machinery; this plugin only
// DELIVERS, through the service it Finds lazily at execute time.
//
// Its default is allow (permission.hpp): the tool reaches no filesystem and no
// process, and its content lands in another session's context only framed
// with its sender, for the recipient to weigh. The receiving side's
// subscription (every session's while this plugin is enabled -- it registers
// the default) is the gate on that end. An operator who treats "inject into
// another agent's context" as a write sets `message_session: ask`.
//
// DEGRADE: a host without the service (null registry or Find miss) answers
// with a clear error result -- a runtime condition, not a crash.

#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::signals_message {

std::unique_ptr<tools::Tool> MakeMessageSessionTool(
    const minimal::plugins::ServiceRegistry* services);

}  // namespace minimal::signals_message
