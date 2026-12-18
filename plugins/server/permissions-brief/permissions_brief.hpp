#pragma once

// permissions-brief: an allow-only session's permission rules, stated in its
// system prompt. Nobody can answer a prompt there (every `minimal -p` run),
// so a model that learns the edges by being denied spends its turns on it --
// a review-lead retried a denied command in one variation after another.

#include <memory>

#include "minimal/agent/context_contributor.hpp"

namespace minimal::permissions_brief {

// A context contributor: for an allow-only session, a "Permissions" section
// rendered once from the rules its calls will meet (tools::DescribeAllowOnly);
// nothing for any other run mode.
std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor();

}  // namespace minimal::permissions_brief
