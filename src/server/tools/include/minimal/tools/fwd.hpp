#pragma once

// Forward declarations of the tool and permission types, for headers that
// name them only by reference or pointer -- so they stay out of tool.hpp's
// and permission_model.hpp's rebuild fan-out. A TU that uses a member
// includes the defining header.

#include <vector>

namespace minimal::tools {

class Tool;
struct ToolContext;
class ToolRegistry;
struct PermissionPolicy;
class PermissionInspector;
struct BoundPermissionModel;
// Matches permission_model.hpp's alias; a repeated alias for the same type is
// well-formed.
using PermissionModels = std::vector<BoundPermissionModel>;

}  // namespace minimal::tools
