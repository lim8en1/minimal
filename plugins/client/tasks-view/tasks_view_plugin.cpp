// tasks-view -- the `{tasks}` status segment, the toggleable `tasks.panel`
// view and its `tasks.find` finder: surfaces over ONE data path, the client
// half of the server's `tasks` plugin (plugins/server/tasks). checklist-view's
// shape: TasksFeed (tasks_feed.hpp) owns every call -- one worker holding the
// server's "changes" stream, polling as the fallback -- and every hook shares
// it regardless of registration order. No surface calls out from a render
// path.

#include <memory>
#include <string>

#include "minimal/client/sdk/client_plugin_abi.h"
#include "policy.hpp"
#include "tasks_feed.hpp"
#include "tasks_panel_view.hpp"

namespace {

namespace plugins = minimal::client::plugins;
using namespace minimal::tasks_view;

// {tasks}: "bg N" while the focused session has N tasks running.
class TasksStatusSegment final : public plugins::StatusSegment {
public:
    explicit TasksStatusSegment(std::shared_ptr<TasksFeed> feed) : feed_(std::move(feed)) {}

    std::string_view id() const override { return "tasks"; }

    std::optional<plugins::StatusPlacement> placement() const override {
        return plugins::StatusPlacement{plugins::StatusPlacement::Side::kLeft, kTasksOrder};
    }

    // Keyed by the frame's own session id; doubles as the feed's focus hint.
    plugins::StatusValue Render(const plugins::TabStatus& focused) const override {
        return {feed_->SegmentText(focused.session_id), ""};
    }

private:
    std::shared_ptr<TasksFeed> feed_;
};

// Focus, pushed: the feed follows the focused session even while neither
// surface is showing.
class TasksObserver final : public plugins::Observer {
public:
    explicit TasksObserver(std::shared_ptr<TasksFeed> feed) : feed_(std::move(feed)) {}
    void OnFocusChanged(const plugins::TabInfo& focused) override {
        feed_->SetFocus(focused.session_id);
    }

private:
    std::shared_ptr<TasksFeed> feed_;
};

// One feed for every hook. WEAK: the registered segment and view own it, so
// it dies with the host's registries while the seams its worker calls are
// still alive (checklist-view's reason).
std::weak_ptr<TasksFeed> shared_instance;
std::shared_ptr<TasksFeed> SharedFeed(plugins::ClientApi* api, plugins::FocusProvider* focus,
                                      plugins::HostUi* ui) {
    auto feed = shared_instance.lock();
    if (feed == nullptr) {
        feed = std::make_shared<TasksFeed>(api, focus);
        feed->SetHostUi(ui);
        shared_instance = feed;
    }
    return feed;
}

}  // namespace

MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS("tasks-view")

extern "C" {

void minimal_client_plugin_register_status_segments(
    plugins::StatusSegmentRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    if (context.client_api == nullptr) return;
    registry.Register(std::make_unique<TasksStatusSegment>(
        SharedFeed(context.client_api, context.focus, context.ui)));
}

void minimal_client_plugin_register_views(
    plugins::ViewRegistry& registry,
    const plugins::ClientPluginRegistrationContext& context) {
    // Every seam or none: the panel cannot fetch without the api, name the
    // focused session without the focus provider, nor draw without the kit.
    if (context.client_api == nullptr || context.focus == nullptr || context.widgets == nullptr) {
        return;
    }
    auto list = std::make_shared<TasksList>(SharedFeed(context.client_api, context.focus, context.ui),
                                            context.focus, context.ui, context.actions,
                                            kUnavailableAfter);
    const TasksViewSeams seams{context.focus, context.ui, context.widgets, context.keys,
                               context.actions};
    registry.Register(std::make_unique<TasksPanelView>(list, seams));
    // The finder opens and closes through the host's view requests: without
    // them it could never be closed.
    if (context.ui != nullptr) registry.Register(std::make_unique<TasksFinderView>(list, seams));
}

// After the segment and view hooks (the host's hook order).
void minimal_client_plugin_register_observers(
    plugins::ObserverRegistry& registry,
    const plugins::ClientPluginRegistrationContext&) {
    if (auto feed = shared_instance.lock()) {
        registry.Register(std::make_unique<TasksObserver>(feed));
    }
}

}  // extern "C"
