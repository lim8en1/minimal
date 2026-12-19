#pragma once

// permissions-brief: a session's permission rules, stated in its system
// prompt, so a model does not learn the edges by being denied -- a
// review-lead retried a denied command in one variation after another.

#include <memory>

#include "minimal/agent/context_contributor.hpp"

namespace minimal::permissions_brief {

// A context contributor: a "Permissions" section rendered once from the rules
// the session's calls will meet -- all of them for an allow-only session,
// where nobody can answer a prompt (tools::DescribeAllowOnly); for any other
// run mode, only what no prompt can approve (tools::DescribeDenied). Nothing
// when there is nothing to state.
std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor();

}  // namespace minimal::permissions_brief
