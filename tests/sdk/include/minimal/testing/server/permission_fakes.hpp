#pragma once

// Permission checkers that answer without an operator, and the policies a
// plugin's permission spec produces, written directly: for a plugin test of a
// permission model, an advisor, or a tool under a decided policy.
//
// Test SDK (scripts/test_sdk_headers.txt, docs/PLUGINS.md "Testing a plugin"):
// server SDK headers and the standard library only, no test framework.

#include <algorithm>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_checker.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace minimal::testing {

class AlwaysAllowPermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        return {tools::PermissionDecision::Allow, {}};
    }
    std::vector<tools::PermissionRequest> seen;
};

class AlwaysDenyPermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        return {tools::PermissionDecision::Deny, {}};
    }
    std::vector<tools::PermissionRequest> seen;
};

// Never consulted; asserting `called` stayed false proves a decision was reached
// without a round-trip (Bypass, AlwaysAllow, AlwaysDeny, or a satisfied grant).
class UnreachablePermissionChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest&) override {
        called = true;
        return {tools::PermissionDecision::Allow, {}};
    }
    bool called = false;
};

// Allows, and takes every grant the disclosure offers -- the "operator clicked
// every 'allow ... this session' button" case, which is what makes the
// second-invocation-is-silent behaviour testable.
class GrantingPermissionChecker : public tools::PermissionChecker {
public:
    explicit GrantingPermissionChecker(std::vector<std::string> keys_to_grant = {})
        // grant_all_ reads keys_, not the parameter: the parameter has already
        // been moved from by the time this initialiser runs.
        : keys_(std::move(keys_to_grant)), grant_all_(keys_.empty()) {}

    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        seen.push_back(request);
        tools::PermissionResponse response{tools::PermissionDecision::Allow, {}};
        for (const auto& offer : request.disclosure.grants) {
            const bool wanted =
                grant_all_ || std::find(keys_.begin(), keys_.end(), offer.key) != keys_.end();
            if (wanted) response.granted_keys.push_back(offer.key);
        }
        return response;
    }

    std::vector<tools::PermissionRequest> seen;

private:
    std::vector<std::string> keys_;
    bool grant_all_;
};

// --- Permission policies -----------------------------------------------------
//
// What a plugin's permission spec produces in production (permission_spec.hpp),
// written directly: one call rule per tool, plus the outside-the-project rule
// every listed tool gets (it only applies to path-bearing tools). A tool with
// no rule ASKS -- the production default for a tool nobody governs.
inline tools::PermissionPolicy Rules(
    std::initializer_list<std::pair<std::string, tools::PermissionMode>> rules,
    tools::PermissionMode outside = tools::PermissionMode::Ask) {
    tools::PermissionPolicy policy;
    for (const auto& [key, mode] : rules) {
        tools::ToolRule rule;
        rule.call.mode = mode;
        rule.call.source = "test";
        rule.outside = tools::ModeRule{outside, {}, "test"};
        policy.tools[key] = std::move(rule);
    }
    return policy;
}

// Adds pattern rules to one tool's call rule (creating it at `mode` first).
inline void AddPatterns(tools::PermissionPolicy& policy, const std::string& key,
                        std::vector<tools::PermissionPatternRule> patterns,
                        tools::PermissionMode mode = tools::PermissionMode::Ask) {
    auto [it, inserted] = policy.tools.try_emplace(key);
    if (inserted) {
        it->second.call = tools::ModeRule{mode, {}, "test"};
        it->second.outside = tools::ModeRule{tools::PermissionMode::Ask, {}, "test"};
    }
    for (auto& pattern : patterns) it->second.call.patterns.push_back(std::move(pattern));
}

// Every tool `keys` names at `mode`, inside the project and out.
inline tools::PermissionPolicy UniformPolicy(const std::vector<std::string>& keys,
                                             tools::PermissionMode mode) {
    tools::PermissionPolicy policy;
    for (const auto& key : keys) {
        tools::ToolRule rule;
        rule.call = tools::ModeRule{mode, {}, "test"};
        rule.outside = tools::ModeRule{mode, {}, "test"};
        policy.tools[key] = std::move(rule);
    }
    return policy;
}

// Every tool registered in `registry` (its permission keys), allowed / denied.
inline tools::PermissionPolicy AllowAllPolicy(const tools::ToolRegistry& registry) {
    return UniformPolicy(registry.PermissionKeys(), tools::PermissionMode::AlwaysAllow);
}
inline tools::PermissionPolicy DenyAllPolicy(const tools::ToolRegistry& registry) {
    return UniformPolicy(registry.PermissionKeys(), tools::PermissionMode::AlwaysDeny);
}

}  // namespace minimal::testing
