#pragma once

// Free helpers over a session's bound permission models: which one claims a
// tool, and the rules the permissions brief shows the model. Apart from
// permission_model.hpp, whose types every preset and context contributor
// reaches, so a change to these recompiles only their callers.

#include <string>
#include <string_view>
#include <vector>

#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools {

// The first bound model claiming `permission_key`, or null. ValidateClaims
// guarantees at most one exists for a statically registered tool.
const BoundPermissionModel* FindClaimant(const PermissionModels& models,
                                         std::string_view permission_key);

// A session's rules as the model's permissions brief describes them, over
// its whole binding: of `keys` (the permission keys of the tools the model
// sees), those no bound model claims, which their spec rule (the
// PermissionPolicy) describes; and once per bound model claiming any of the
// rest, its DescribeForModel -- a model with no entries left out, its keys
// in undescribed_keys so the brief can still name them (as is a model whose
// DescribeForModel throws: it costs its own line only). Nothing here names a
// plugin or a config key; the wording is the brief's.
struct ModelFacingRules {
    std::vector<std::string> spec_keys;
    std::vector<ModelRules> model_rules;
    std::vector<std::string> undescribed_keys;
};
ModelFacingRules RulesForModel(const PermissionModels& models,
                               const std::vector<std::string>& keys);

}  // namespace minimal::tools
