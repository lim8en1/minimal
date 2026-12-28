#pragma once

// The `trust` endpoint: the operator's answer for a project directory, over
// the generic PluginCall channel (PluginCall("trust", <method>, <json>)). The
// TUI asks at startup -- "trust this directory?" -- when nothing is recorded
// for the directory it starts in. Core provides it beside the `plugins`
// endpoint; the answers are the same ones /trust-directory and
// /untrust-directory record.
//
// Methods (payloads and answers are JSON):
//   status {project_root}  -> {mode: "trusted" | "all" | "none", root,
//                              decision: "undecided" | "trusted" | "declined",
//                              found: "2 agents, 1 skill"}
//                             -- `root` is the git root the answer covers;
//                             empty (and "undecided") for an empty or
//                             relative project_root
//   decide {project_root, trust: bool} -> {root, decision}
// A refusal answers {error: "..."}: a mode other than "trusted" (nothing to
// decide), no project directory, or the state file not written.

#include <memory>
#include <string>

#include "minimal/config/project_trust.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"

namespace minimal::plugins {

inline constexpr const char* kProjectTrustEndpointName = "trust";

class ProjectTrustEndpoint final : public PluginEndpoint {
public:
    explicit ProjectTrustEndpoint(config::ProjectTrust& trust) : trust_(trust) {}

    std::string Call(const std::string& method, const std::string& json_payload) override;
    bool Subscribe(const std::string&, const std::string&,
                   std::shared_ptr<PluginSubscriptionSink>) override {
        return false;
    }

private:
    config::ProjectTrust& trust_;
};

}  // namespace minimal::plugins
