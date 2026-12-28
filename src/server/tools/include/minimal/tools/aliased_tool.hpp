#pragma once

#include <memory>
#include <string>

#include "minimal/tools/tool.hpp"

namespace minimal::tools {

// A tool registered under a surface name different from the one it declared --
// the plugins.json alias mechanism (ARCHITECTURE.md, "Name collisions and
// aliases"). The ONLY difference from the wrapped tool is spec(): `name` and
// `definition.name` are rewritten to the alias, so what the model sees matches
// the registry key. Everything else -- execute, disclosure, path extraction,
// the write rule, and every declarative virtual -- behaves exactly as the plugin
// wrote it. The declarative forwarders are load-bearing: an aliased bash that
// defaulted parallel_safe() to true would race, and an aliased bash that
// presented no pattern subject would slip every bash pattern rule.
//
// The wrapper exists because ToolSpec is const on every Tool: without it an
// alias could re-key the registry map while the definition still advertised the
// original name, and a model calling the advertised name would find nothing.
class AliasedTool : public Tool {
public:
    AliasedTool(std::shared_ptr<Tool> inner, std::string surface_name);

    const ToolSpec& spec() const override;
    ToolResult execute(const nlohmann::json& input, ToolContext& ctx) override;
    bool path_confinement_supported() const override;
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override;
    std::optional<std::string> PatternSubject(const nlohmann::json& input) const override;
    std::optional<std::vector<std::string>> PatternStages(const nlohmann::json& input) const override;
    bool PatternAllowEligible(const nlohmann::json& input) const override;
    std::string_view write_rule() const override { return inner_->write_rule(); }
    FileWrites WritesFiles(const nlohmann::json& input, const ToolContext& ctx) const override;
    std::string_view read_rule() const override { return inner_->read_rule(); }
    FileReads ReadsFiles(const nlohmann::json& input, const ToolContext& ctx) const override;
    std::vector<std::string> PatternRestrictSubjects(const nlohmann::json& input) const override;
    std::string_view config_namespace() const override;
    bool parallel_safe() const override;
    bool backgroundable() const override { return inner_->backgroundable(); }
    bool ends_turn() const override { return inner_->ends_turn(); }
    std::optional<PermissionMode> mode_override_for(const nlohmann::json& input,
                                                    const ToolContext& ctx) const override;
    PermissionDisclosure Disclose(const nlohmann::json& input, const ToolContext& ctx) const override;
    std::string Summary(const nlohmann::json& input) const override { return inner_->Summary(input); }

private:
    std::shared_ptr<Tool> inner_;
    ToolSpec spec_;  // a copy of inner_->spec() with name/definition.name rewritten
};

}  // namespace minimal::tools
