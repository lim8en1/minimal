#include "tasks_panel_view.hpp"

#include <utility>

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>

#include "minimal/client/sdk/widget_types.hpp"

namespace minimal::tasks_view {

namespace {

// The kit's list, following the focused session: each session keeps its
// own filters, unfolded rows and cursor (the model's scope), switched to
// before the list draws or takes a key. Escape-aware on the list's behalf:
// the modal host asks the root whether the finder wants the key (to clear
// its text) before it closes the window.
class FollowingFocus final : public ftxui::ComponentBase, public client::EscapeAware {
public:
    FollowingFocus(std::shared_ptr<TasksList> list, ftxui::Component inner)
        : list_(std::move(list)), inner_(std::move(inner)) {
        Add(inner_);
    }
    ftxui::Element OnRender() override {
        list_->FollowFocus();
        return inner_->Render();
    }
    bool OnEvent(ftxui::Event event) override {
        list_->FollowFocus();
        return inner_->OnEvent(std::move(event));
    }
    bool Focusable() const override { return true; }
    bool WantsEscape() const override {
        const auto* aware = dynamic_cast<const client::EscapeAware*>(inner_.get());
        return aware != nullptr && aware->WantsEscape();
    }

private:
    std::shared_ptr<TasksList> list_;
    ftxui::Component inner_;
};

ftxui::Component Following(const std::shared_ptr<TasksList>& list, ftxui::Component inner) {
    return ftxui::Make<FollowingFocus>(list, std::move(inner));
}

}  // namespace

TasksPanelView::TasksPanelView(std::shared_ptr<TasksList> list, TasksViewSeams seams)
    : list_(std::move(list)), seams_(seams),
      spec_{kPanelViewId, "tasks", plugins::ViewPlacement::Panel, "alt+r"} {
    spec_.actions = TasksActions();
}

ftxui::Component TasksPanelView::component() {
    // Built on first ask, not at registration: the kit's slot is filled
    // only once every plugin has registered. No title: the panel's frame
    // already names it.
    if (component_ != nullptr) return component_;
    if (seams_.widgets == nullptr) return component_ = ftxui::Renderer([] { return ftxui::text(""); });
    plugins::ListViewCallbacks callbacks;
    callbacks.on_select = [list = list_](const ListRow& row) { list->OnSelect(row); };
    if (seams_.ui != nullptr) {
        callbacks.on_find = [ui = seams_.ui] { ui->ShowView(kFinderViewId); };
    }
    component_ = Following(
        list_, seams_.widgets->ListView(list_->model(),
                                        list_->Spec(theme_, seams_.keys, ""),
                                        std::move(callbacks), theme_));
    return component_;
}

TasksFinderView::TasksFinderView(std::shared_ptr<TasksList> list, TasksViewSeams seams)
    : list_(std::move(list)), seams_(seams),
      // No default key: `/` in the panel opens it; bind "tasks.find" to
      // reach it from anywhere.
      spec_{kFinderViewId, "find a task", plugins::ViewPlacement::Modal} {
    spec_.actions = TasksActions();
}

ftxui::Component TasksFinderView::component() {
    if (component_ != nullptr) return component_;
    if (seams_.widgets == nullptr) return component_ = ftxui::Renderer([] { return ftxui::text(""); });
    plugins::ListViewCallbacks callbacks;
    plugins::HostUi* ui = seams_.ui;
    callbacks.on_select = [list = list_, ui](const ListRow& row) {
        // The chosen row is the cursor's in the panel too (one model); the
        // panel shows it.
        list->OnSelect(row);
        if (ui != nullptr) {
            ui->CloseView(kFinderViewId);
            ui->ShowView(kPanelViewId);
        }
    };
    callbacks.on_close = [ui] {
        if (ui != nullptr) ui->CloseView(kFinderViewId);
    };
    component_ = Following(
        list_, seams_.widgets->ListFinder(list_->model(),
                                          list_->Spec(theme_, seams_.keys, "find a task"),
                                          std::move(callbacks), theme_));
    return component_;
}

}  // namespace minimal::tasks_view
