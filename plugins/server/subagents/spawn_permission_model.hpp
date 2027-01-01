#pragma once

// spawn_subagent's permission model: the spawn is gated per TARGET preset
// (permission.hpp states the slice and the defaults). A child's authority
// comes from trusted definitions -- this rule, the parent preset's
// permissions for it, the child preset's own rules -- never from what its
// parent may do: a read-only orchestrator may start executors that write.

#include <memory>
#include <string>
#include <vector>

#include "minimal/tools/permission_model.hpp"

namespace minimal::subagents {

std::shared_ptr<const tools::PermissionModel> MakeSpawnPermissionModel();

// What the spawn layer bound in `models` (a preset's permission_models)
// answers for starting `target`: the plugin default, the operator's rule,
// then the preset's. The default alone when no spawn layer is bound.
tools::PermissionMode SpawnModeIn(const tools::PermissionModels& models,
                                  const std::string& target);

// The target presets the preset's own slice names, in its list or its
// targets (none when no spawn layer is bound): what the definition builder
// checks against the presets that exist.
std::vector<std::string> PresetSpawnTargets(const tools::PermissionModels& models);

}  // namespace minimal::subagents
