#include "permissions_brief.hpp"

#include "minimal/tools/permission_model.hpp"

namespace minimal::permissions_brief {
namespace {

class PermissionsBrief final : public agent::ContextContributor {
public:
    std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
        // Normal asks a human and bypass approves: only allow-only leaves the
        // model alone with the rules.
        if (request.run_mode != tools::PermissionRunMode::AllowOnly) return std::nullopt;
        if (request.permission_policy == nullptr || request.permission_models == nullptr) {
            return std::nullopt;
        }
        return agent::ContextSection{
            "Permissions",
            tools::DescribeAllowOnly(*request.permission_policy, *request.permission_models,
                                     request.tool_keys, request.permissions_narrowed)};
    }
};

}  // namespace

std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor() {
    return std::make_shared<PermissionsBrief>();
}

}  // namespace minimal::permissions_brief
