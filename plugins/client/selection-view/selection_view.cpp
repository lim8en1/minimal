#include "selection_view.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <utility>

#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/rebuilding.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::selection_view {

// The model chooser's non-model rows: not refs (no '/'), so no model can
// collide with them.
namespace {
constexpr const char* kDefaultRowId = "<default>";
// The agents view's: a preset's name is a file stem, never with a '/'.
constexpr const char* kDefaultAgentRowId = "/default";
constexpr const char* kInheritRowId = "<inherit>";

// The focused tab (Tabs() lists it first); empty when the host offers no
// focus seam or no tab is open.
plugins::TabInfo FocusedTab(const Seams& seams) {
    if (seams.focus == nullptr) return {};
    auto tabs = seams.focus->Tabs();
    return tabs.empty() ? plugins::TabInfo{} : std::move(tabs.front());
}
}  // namespace

std::vector<client::MenuRow> BuildAgentRows(const std::vector<v1::AgentPresetSummary>& presets,
                                            const std::string& filter,
                                            const std::string& current,
                                            const std::string& default_name) {
    const std::string needle = client::ToLower(filter);
    std::vector<client::MenuRow> rows;
    // First with no filter; with one, after the presets it matches, so
    // Enter on a typed name picks that preset, never the default for it.
    const bool with_default =
        !default_name.empty() && client::MatchesFilter(needle, {"default", default_name});
    if (with_default && needle.empty()) {
        rows.push_back({"default (" + default_name + ")", kDefaultAgentRowId, /*header=*/false});
    }
    for (const auto& preset : presets) {
        if (!client::MatchesFilter(needle, {preset.name(), preset.description()})) continue;
        std::string label = preset.name();
        // The mark beside the name: after the description, a narrow menu
        // clipped it off first.
        if (!current.empty() && preset.name() == current) label += "  (current)";
        if (!preset.description().empty()) {
            // One row: a newline in a preset's description made it two.
            std::string description = preset.description();
            std::replace(description.begin(), description.end(), '\n', ' ');
            label += "  ·  " + client::StripControlChars(description);
        }
        rows.push_back({std::move(label), preset.name(), /*header=*/false, preset.color()});
    }
    if (with_default && !needle.empty()) {
        rows.push_back({"default (" + default_name + ")", kDefaultAgentRowId, /*header=*/false});
    }
    return rows;
}

struct AgentsState {
    std::mutex mtx;
    std::vector<v1::AgentPresetSummary> presets;
    std::string default_name;  // the server's default preset ("" = none)
    bool loading = true;
    std::string error;
    // The filter and cursor, kept across the rebuild an arriving list causes.
    std::shared_ptr<client::MenuMemory> memory = std::make_shared<client::MenuMemory>();
    // Bumped by every open: a fetch answers only the open that asked, never
    // a newer one (an older open's slow answer cleared its loading line).
    std::uint64_t open = 0;
};

AgentsView::AgentsView(Seams seams)
    : seams_(seams),
      state_(std::make_shared<AgentsState>()),
      worker_(std::make_unique<plugins::TaskWorker>("selection-view", [ui = seams.ui] {
          ui->RequestRedraw();
      })) {}

AgentsView::~AgentsView() = default;

const plugins::ViewSpec& AgentsView::spec() const {
    static const plugins::ViewSpec kSpec{kAgentsViewId, "switch agent preset",
                                         plugins::ViewPlacement::Modal, {}, kAgentsViewId};
    return kSpec;
}

void AgentsView::OnShow() const {
    std::uint64_t open = 0;
    {
        std::lock_guard<std::mutex> lock(state_->mtx);
        state_->loading = true;
        state_->error.clear();
        state_->presets.clear();
        state_->default_name.clear();
        state_->memory = std::make_shared<client::MenuMemory>();  // a fresh open, a fresh filter
        open = ++state_->open;
    }
    stale_->store(true);
    worker_->Post([state = state_, stale = stale_, api = seams_.api, open] {
        std::string error;
        std::optional<v1::ListAgentPresetsResponse> answer;
        // A throw left the modal on "loading…" for good: it is a failure.
        try {
            answer = api->ListAgentPresets(&error);
        } catch (const std::exception& thrown) {
            error = thrown.what();
        } catch (...) {
            error.clear();
        }
        std::lock_guard<std::mutex> lock(state->mtx);
        if (state->open != open) return;   // superseded by a later open
        state->loading = false;
        if (answer) {
            state->presets.assign(answer->presets().begin(), answer->presets().end());
            state->default_name = answer->default_agent_preset();
        } else {
            state->error = error.empty() ? "the agent list is unavailable" : error;
        }
        stale->store(true);  // rebuilt with the list at the next frame
    });
}

ftxui::Component AgentsView::component() {
    return ftxui::Make<client::RebuildingComponent>(stale_, [seams = seams_, state = state_,
                                                             theme = &theme_] {
        std::vector<v1::AgentPresetSummary> presets;
        std::string default_name;
        client::FilterableMenuSpec spec{
            .window_title = "switch agent preset",
            .hint_line = " enter: switch  ·  esc: close",
            .empty_message = " (no agent presets match)",
        };
        {
            std::lock_guard<std::mutex> lock(state->mtx);
            presets = state->presets;
            default_name = state->default_name;
            spec.status = {state->loading, state->error, state->memory};
        }
        // Nothing to list is not a filter matching nothing.
        if (presets.empty() && default_name.empty()) spec.empty_message = " (no agent presets)";
        const auto close = [ui = seams.ui] { ui->CloseView(kAgentsViewId); };
        return seams.widgets->FilterableMenuModal(
            [presets = std::move(presets), current = FocusedTab(seams).agent_preset,
             default_name](const std::string& filter) {
                return BuildAgentRows(presets, filter, current, default_name);
            },
            spec,
            {.on_select =
                 [actions = seams.actions, close, default_name](const client::MenuRow& row) {
                     if (row.id == kDefaultAgentRowId) {
                         actions->ChooseDefaultAgent(default_name);
                     } else {
                         actions->ChooseAgent(row.id);
                     }
                     close();
                 },
             .on_close = close},
            *theme);
    }, [state = state_] {
        // While a filter is typed Escape clears it (the menu's hint says
        // so) instead of the host closing the picker.
        std::lock_guard<std::mutex> lock(state->mtx);
        return state->memory != nullptr && !state->memory->filter.empty();
    });
}

ModelsView::ModelsView(Seams seams, bool for_subagents)
    : seams_(seams),
      for_subagents_(for_subagents),
      worker_(std::make_unique<plugins::TaskWorker>("selection-view models")) {}

ModelsView::~ModelsView() = default;

const plugins::ViewSpec& ModelsView::spec() const {
    static const plugins::ViewSpec kModels{kModelsViewId, "switch model",
                                           plugins::ViewPlacement::Modal, {}, kModelsViewId};
    static const plugins::ViewSpec kSubagents{kSubagentModelsViewId, "subagent model",
                                              plugins::ViewPlacement::Modal, {},
                                              kSubagentModelsViewId};
    return for_subagents_ ? kSubagents : kModels;
}

ftxui::Component ModelsView::component() {
    plugins::TaskWorker* worker = worker_.get();
    return ftxui::Make<client::RebuildingComponent>(stale_, [seams = seams_,
                                                             subagents = for_subagents_,
                                                             theme = &theme_, worker] {
        const char* view_id = subagents ? kSubagentModelsViewId : kModelsViewId;
        // What the server names its default, from the fetch, for the
        // default row's choice.
        auto default_ref = std::make_shared<std::string>();
        auto guard = std::make_shared<std::mutex>();
        client::ModelSelectorSpec spec;
        spec.window_title = subagents ? "subagent model" : "switch model";
        spec.select_hint = "switch";
        spec.fetch = [api = seams.api, default_ref, guard](bool refresh, std::string& error) {
            auto answer = api->ListModels(refresh, &error);
            if (answer) {
                std::lock_guard<std::mutex> lock(*guard);
                *default_ref = answer->default_model();
            }
            return answer;
        };
        spec.post = [worker](std::function<void()> task) { worker->Post(std::move(task)); };
        spec.redraw = [ui = seams.ui] { ui->RequestRedraw(); };
        // Left open while a refresh lands, the list follows it.
        spec.catalog_generation = [ui = seams.ui] { return ui->ModelCatalog().generation; };
        spec.leading_row_label = "same as parent";  // the subagent form's
        spec.leading_row_id = subagents ? kInheritRowId : kDefaultRowId;
        spec.leading_row_is_default = !subagents;
        spec.allow_custom = true;
        // The subagent model is no tab's model: nothing to mark there.
        if (!subagents) spec.current_ref = FocusedTab(seams).model;
        const auto close = [ui = seams.ui, view_id] { ui->CloseView(view_id); };
        return seams.widgets->ModelSelector(
            std::move(spec),
            {.on_select =
                 [actions = seams.actions, subagents, default_ref, guard,
                  close](const std::string& ref) {
                     if (subagents) {
                         actions->SetSubagentModel(ref == kInheritRowId ? "inherit" : ref);
                     } else if (ref == kDefaultRowId) {
                         std::lock_guard<std::mutex> lock(*guard);
                         actions->ChooseDefaultModel(*default_ref);
                     } else {
                         actions->ChooseModel(ref);
                     }
                     close();
                 },
             .on_close = close},
            *theme);
    });
}

}  // namespace minimal::selection_view
