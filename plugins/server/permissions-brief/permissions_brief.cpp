#include "permissions_brief.hpp"

#include "minimal/tools/permission_model.hpp"

namespace minimal::permissions_brief {
namespace {

class PermissionsBrief final : public agent::ContextContributor {
public:
    std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
        if (request.permission_policy == nullptr || request.permission_models == nullptr) {
            return std::nullopt;
        }
        // Allow-only leaves the model alone with the rules: all of them.
        // Elsewhere an ask reaches a human (or bypass approves it), so what
        // the model cannot learn by asking is only what is denied outright.
        std::string body =
            request.run_mode == tools::PermissionRunMode::AllowOnly
                ? tools::DescribeAllowOnly(*request.permission_policy,
                                           *request.permission_models, request.tool_keys,
                                           request.permissions_narrowed)
                : tools::DescribeDenied(*request.permission_policy, *request.permission_models,
                                        request.tool_keys, request.permissions_narrowed);
        if (body.empty()) return std::nullopt;
        return agent::ContextSection{"Permissions", std::move(body), ""};
    }
};

}  // namespace

std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor() {
    return std::make_shared<PermissionsBrief>();
}

}  // namespace minimal::permissions_brief
