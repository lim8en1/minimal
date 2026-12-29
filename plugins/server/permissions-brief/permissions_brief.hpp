#pragma once

// permissions-brief: a session's permission rules, stated in its system
// prompt, so a model does not learn the edges by being denied -- a
// review-lead retried a denied command in one variation after another.

#include <memory>
#include <string>
#include <vector>

#include "minimal/agent/context_contributor.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::permissions_brief {

// A context contributor: a "Permissions" section rendered once from the rules
// the session's calls will meet -- all of them for an allow-only session,
// where nobody can answer a prompt (DescribeAllowOnly); for any other run
// mode, only what no prompt can approve (DescribeDenied). Nothing when there
// is nothing to state.
std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor();

// "<scope>: <subject>=<mode> (<note>), ..." -- one permission model's line,
// worded the same for every model.
std::string RenderModelRules(const tools::ModelRules& rules);

// The body of an allow-only session's section: what each of `keys` (the
// permission keys spec rules govern, of the tools the model sees) may do,
// ask folded to deny as AllowOnly folds it. Nobody can answer a prompt
// there, so a model that learns the edges by being denied spends its turns
// on it -- a review-lead retried a denied command in variation after
// variation. Tools a permission model claims are left to `models` (one per
// model, its DescribeForModel); `undescribed`, the keys of a model that lists
// nothing, get a line saying so. Each listed rule's brief note
// (tools::BriefNote::allow_only) follows the lines, once, for a rule whose
// allow patterns gate it (a mode that is not allow). `narrowed`: an
// operator-only floor may deny more than these say.
std::string DescribeAllowOnly(const tools::PermissionPolicy& policy,
                              const std::vector<std::string>& keys,
                              const std::vector<tools::ModelRules>& models, bool narrowed,
                              const std::vector<std::string>& undescribed = {});

// The body of any other session's section: only what no prompt can approve
// -- a tool whose mode denies (and its exceptions), the patterns that deny
// within a tool that otherwise runs or asks, the same outside the project.
// A model told nothing found a deny by hitting it, and a bare denial sent it
// probing variations instead of working. Tools with nothing denied are left
// out, and so is a model's line (its whole rule) with no entry that denies;
// a listed rule's note (tools::BriefNote::denied) follows, once. Empty when
// nothing is denied.
std::string DescribeDenied(const tools::PermissionPolicy& policy,
                           const std::vector<std::string>& keys,
                           const std::vector<tools::ModelRules>& models, bool narrowed);

}  // namespace minimal::permissions_brief
