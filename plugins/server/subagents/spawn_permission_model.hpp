#pragma once

// spawn_subagent's permission model: the spawn is gated per TARGET preset
// (permission.hpp states the slice and the defaults). A child's authority
// comes from trusted definitions -- this rule, the parent preset's
// allow-list, the child preset's own rules -- never from what its parent may
// do: a read-only orchestrator may start executors that write.

#include <memory>

#include "minimal/tools/permission_model.hpp"

namespace minimal::subagents {

std::shared_ptr<const tools::PermissionModel> MakeSpawnPermissionModel();

}  // namespace minimal::subagents
