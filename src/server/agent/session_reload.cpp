// Session::ReloadPrompt -- /reload's mechanism: the session's prompt and
// tools rebuilt from the files on disk, at a turn boundary, all at once.

#include <algorithm>
#include <exception>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/reload_registry.hpp"
#include "minimal/agent/session.hpp"

namespace minimal::agent {

namespace {

// The context tail's sections by title: what each <context-section> frame
// holds (llm::RenderContextSection). A body cannot forge a frame -- its own
// "<context-section" is escaped -- so the frames are the sections.
std::map<std::string, std::string> SectionsByTitle(std::string_view tail) {
    constexpr std::string_view kOpen = "<context-section title=\"";
    constexpr std::string_view kClose = "</context-section>";
    std::map<std::string, std::string> out;
    std::size_t at = 0;
    while ((at = tail.find(kOpen, at)) != std::string_view::npos) {
        const std::size_t title_start = at + kOpen.size();
        const std::size_t title_end = tail.find('"', title_start);
        const std::size_t end = tail.find(kClose, title_start);
        if (title_end == std::string_view::npos || end == std::string_view::npos) break;
        std::string title(tail.substr(title_start, title_end - title_start));
        out[std::move(title)] += std::string(tail.substr(at, end + kClose.size() - at));
        at = end + kClose.size();
    }
    return out;
}

// Tool definitions by name, for the before/after diff.
std::map<std::string, const llm::ToolDefinition*> ToolsByName(
    const std::vector<llm::ToolDefinition>& tools) {
    std::map<std::string, const llm::ToolDefinition*> out;
    for (const auto& tool : tools) out[tool.name] = &tool;
    return out;
}

}  // namespace

commands::PromptReload Session::ReloadPrompt() {
    commands::PromptReload result;
    if (presets_ == nullptr) {
        result.error = "this session cannot reload its prompt";
        return result;
    }

    // The caches first: what the rebuild below reads comes from them.
    if (params_.environment.reloadables != nullptr) {
        for (auto& outcome :
             params_.environment.reloadables->ReloadAll(ReloadScope{params_.project_root})) {
            result.caches.push_back({std::move(outcome.name), std::move(outcome.report.changed),
                                     std::move(outcome.report.problems)});
        }
    }
    if (launched_sessions_) result.launched_sessions = launched_sessions_();

    // Everything new is built before anything is committed: a preset or a
    // prompt that does not load leaves the session exactly as it was. Same
    // key, same root, same child-ness; the model is the one the session
    // runs, as /agent keeps it.
    AgentPreset next;
    std::string prefix;
    try {
        const std::optional<common::ModelRef> model =
            model_override_ ? model_override_ : std::optional<common::ModelRef>(preset_.model_ref);
        next = presets_->Resolve(preset_.key, params_.project_root,
                                 /*for_child=*/params_.depth > 0, model);
        if (!params_.system_prefix_prompt.empty()) {
            prefix = presets_->LoadPrefixPrompt(params_.system_prefix_prompt);
        }
    } catch (const std::exception& error) {
        result.error = error.what();
        return result;
    } catch (...) {
        result.error = "agent preset '" + preset_.key + "' threw a non-standard exception";
        return result;
    }

    const RequestBuilder::SystemAndTools before = loop_->SystemAndTools();
    const std::string tail_before = loop_->project_context();
    const std::string compression_before = preset_.compression_prompt;
    std::string strategy_before = loop_->EffectiveCompactionStrategy();

    // ApplyPreset re-renders the context tail for the new preset, swaps the
    // policies and the tool sources, and announces the metadata; it refuses
    // only when the provider cannot be reached, having changed nothing.
    try {
        if (std::string refusal = ApplyPreset(std::move(next)); !refusal.empty()) {
            result.error =
                "agent preset '" + preset_.key + "' could not be applied (" + refusal + ")";
            return result;
        }
    } catch (const std::exception& error) {
        // Not "could not be applied": ApplyPreset commits the preset before
        // it rebuilds the policies and tool sources, so a throw is almost
        // always a swap left part-way, and the session is not as it was.
        result.partial = true;
        result.error = "agent preset '" + preset_.key + "' failed part-way through applying (" +
                       std::string(error.what()) + ")";
        return result;
    } catch (...) {
        result.partial = true;
        result.error = "agent preset '" + preset_.key +
                       "' failed part-way through applying (a non-standard exception)";
        return result;
    }
    // A session started without a prefix prompt keeps whatever prefix it has.
    if (!params_.system_prefix_prompt.empty()) loop_->SetSystemPrefix(std::move(prefix));
    // The settings-level compaction strategy /config set since the session
    // started (or last reloaded): taken here, never at a turn, since its
    // request tools are part of the request.
    if (params_.environment.compaction_strategy != nullptr) {
        loop_->SetCompactionStrategy(*params_.environment.compaction_strategy->Get());
    }
    result.compaction_strategy_before = std::move(strategy_before);
    result.compaction_strategy_after = loop_->EffectiveCompactionStrategy();

    const RequestBuilder::SystemAndTools after = loop_->SystemAndTools();
    result.system_bytes_before = before.system ? before.system->size() : 0;
    result.system_bytes_after = after.system ? after.system->size() : 0;
    result.system_changed = before.system != after.system;
    const auto tools_before = ToolsByName(before.tools);
    const auto tools_after = ToolsByName(after.tools);
    for (const auto& [name, tool] : tools_after) {
        const auto it = tools_before.find(name);
        if (it == tools_before.end()) {
            result.tools_added.push_back(name);
        } else if (it->second->description != tool->description ||
                   it->second->input_schema != tool->input_schema ||
                   it->second->strict != tool->strict) {
            result.tools_changed.push_back(name);
        }
    }
    for (const auto& [name, tool] : tools_before) {
        if (tools_after.count(name) == 0) result.tools_removed.push_back(name);
    }
    const auto sections_before = SectionsByTitle(tail_before);
    const auto sections_after = SectionsByTitle(loop_->project_context());
    for (const auto& [title, text] : sections_after) {
        const auto it = sections_before.find(title);
        if (it == sections_before.end()) {
            result.sections_added.push_back(title);
        } else if (it->second != text) {
            result.sections_changed.push_back(title);
        }
    }
    for (const auto& [title, text] : sections_before) {
        if (sections_after.count(title) == 0) result.sections_removed.push_back(title);
    }
    result.compression_prompt_changed = compression_before != preset_.compression_prompt;
    result.next_request_tokens = loop_->EstimateContextTokens();
    logger_.info("session {}: prompt reloaded ({})", params_.session_id,
                 result.request_changed() ? "the request changed" : "unchanged");
    return result;
}

}  // namespace minimal::agent
