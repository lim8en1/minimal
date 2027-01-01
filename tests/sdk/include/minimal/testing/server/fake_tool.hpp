#pragma once

// A configurable tool, for a plugin test of anything that wraps or watches
// tools: a round guard, a hook, a permission model.
//
// Test SDK (scripts/test_sdk_headers.txt, docs/PLUGINS.md "Testing a plugin"):
// server SDK headers and the standard library only, no test framework.

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/tools/permission_types.hpp"
#include "minimal/tools/tool.hpp"

namespace minimal::testing {

// Configurable tool. Records every invocation; can claim a path so the
// out-of-workdir composition can be exercised.
//
// Thread-safe by construction: parallel dispatch may invoke a parallel-safe
// tool CONCURRENTLY within one round, and a fake that models a parallel-safe
// tool must tolerate that -- the same obligation a real plugin tool takes on
// with parallel_safe() == true (ToolContext is per-invocation; this fake's own
// recording needs the mutex).
class FakeTool : public tools::Tool {
public:
    explicit FakeTool(std::string name, std::string result_text = "ok")
        : result_text_(std::move(result_text)) {
        spec_.name = std::move(name);
        spec_.definition.name = spec_.name;
        spec_.definition.description = "fake tool";
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            calls.push_back(input);
        }
        if (ctx.emit_output) ctx.emit_output(result_text_);
        // A tool opts its own text into reference resolution; the fake opts
        // in its whole result when a test asks it to.
        std::string text =
            resolve_references_ ? ctx.ResolveToolReferences(result_text_) : result_text_;
        return tools::ToolResult{is_error_, std::move(text), display_, turn_result_, turn_failure_};
    }

    bool path_confinement_supported() const override { return path_key_.has_value(); }
    std::optional<std::string> ExtractPath(const nlohmann::json& input) const override {
        if (!path_key_) return std::nullopt;
        if (!input.contains(*path_key_)) return std::nullopt;
        return input.at(*path_key_).get<std::string>();
    }

    // Pattern-subject support, two flavors: command_subject_ mimics bash (the
    // subject is input["command"], not a path); otherwise the base default
    // applies (ExtractPath for confinement tools).
    std::optional<std::string> PatternSubject(const nlohmann::json& input) const override {
        if (!command_subject_) return tools::Tool::PatternSubject(input);
        if (!input.contains("command")) return std::nullopt;
        return input.at("command").get<std::string>();
    }
    void set_command_subject(bool value) { command_subject_ = value; }

    // Stage support, mirroring the command-subject split: when set, stages
    // come from a fixed list (or input["stages"] when present, per-call).
    std::optional<std::vector<std::string>> PatternStages(
        const nlohmann::json& input) const override {
        if (!command_subject_) return tools::Tool::PatternStages(input);
        if (input.contains("stages") && input.at("stages").is_array()) {
            return input.at("stages").get<std::vector<std::string>>();
        }
        if (stages_.has_value()) return *stages_;
        return std::nullopt;
    }
    void set_stages(std::optional<std::vector<std::string>> value) { stages_ = std::move(value); }


    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        if (!disclosure_) return tools::Tool::Disclose(input, ctx);
        return *disclosure_;
    }

    void set_path_key(std::string key) { path_key_ = std::move(key); }
    void set_description(std::string text) { spec_.definition.description = std::move(text); }
    void set_input_schema(nlohmann::json schema) {
        spec_.definition.input_schema = std::move(schema);
    }
    void set_resolve_references(bool value) { resolve_references_ = value; }
    void set_is_error(bool value) { is_error_ = value; }
    void set_display(nlohmann::json display) { display_ = std::move(display); }
    void set_turn_result(nlohmann::json value) { turn_result_ = std::move(value); }
    void set_turn_failure(std::string reason) { turn_failure_ = std::move(reason); }
    // Declared like a real turn-ending tool: whenever it can end the turn.
    bool ends_turn() const override { return turn_result_.has_value() || turn_failure_.has_value(); }
    void set_disclosure(tools::PermissionDisclosure disclosure) {
        disclosure_ = std::move(disclosure);
    }

    std::vector<nlohmann::json> calls;
    // `calls.size()` read under the lock: for a test asserting on a tool a
    // session worker may still be running.
    std::size_t call_count() {
        std::lock_guard<std::mutex> lock(mu_);
        return calls.size();
    }

private:
    tools::ToolSpec spec_;
    std::string result_text_;
    std::optional<std::string> path_key_;
    bool command_subject_ = false;
    std::optional<std::vector<std::string>> stages_;
    std::optional<tools::PermissionDisclosure> disclosure_;
    bool is_error_ = false;
    bool resolve_references_ = false;
    nlohmann::json display_ = nullptr;
    std::optional<nlohmann::json> turn_result_;
    std::optional<std::string> turn_failure_;
    // Guards `calls` against concurrent executes (parallel dispatch).
    std::mutex mu_;
};

}  // namespace minimal::testing
