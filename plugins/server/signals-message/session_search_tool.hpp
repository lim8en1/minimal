#pragma once

// The `search_sessions` tool: find the sessions this one can message -- its
// parent, its children, other work in the project -- with their ids, which
// message_session takes. Read-only: it lists what core.session_support lists
// and changes nothing.

#include <memory>

#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::signals_message {

std::unique_ptr<tools::Tool> MakeSearchSessionsTool(const plugins::ServiceRegistry* services);

}  // namespace minimal::signals_message
