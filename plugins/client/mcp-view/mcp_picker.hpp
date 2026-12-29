#pragma once

// The /mcp picker, as a Modal plugin view with id "mcp" -- the view_hint the
// server-side mcp plugin's bare `/mcp` answers with. A flat filterable list
// over the mcp plugin's endpoint ("mcp.endpoint": `list`, `set_enabled`);
// Enter on a row toggles that server's enabled flag live, then re-fetches so
// the list shows the server's actual post-toggle status rather than an
// optimistic local flip. Escape closes the view, but clears a typed filter
// first.
//
// Every PluginCall runs on the view's own worker thread -- the UI thread
// never blocks on the server. OnShow queues a fresh fetch; the component
// rebuilds its menu at render time when a newer snapshot has landed.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>
#include <nlohmann/json.hpp>

#include "mcp_picker_model.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/task_worker.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "minimal/client/sdk/theme.hpp"

namespace minimal::mcp_view {

namespace plugins = minimal::client::plugins;

// The data half: the worker, the queue, the latest snapshot. Shared between
// the view and its component (the component outlives nothing; both are
// process-lifetime, this .so is never unloaded).
class McpFeed {
public:
    // `ui` (optional): asked for a repaint whenever a fetch lands, so the
    // picker leaves "loading" as soon as the list arrives.
    McpFeed(plugins::ClientApi* api, plugins::HostUi* ui = nullptr);
    ~McpFeed();

    void Refresh();
    // Flips `name`'s enabled flag (read when the task runs, from the newest
    // snapshot), then refreshes. One at a time: refused while a toggle or
    // its refetch is in flight.
    void Toggle(const std::string& name);

    // The latest snapshot and its generation (bumped per landed fetch).
    std::uint64_t generation() const;
    std::vector<McpServerStatus> snapshot() const;
    std::string status() const;  // "" | "loading" | an error line
    // The server a toggle is in flight for ("" = none), and why the last
    // toggle failed ("" = it did not).
    std::string pending() const;
    std::string action_error() const;

private:
    // `toggled`: this fetch is a toggle's refetch -- it ends the toggle,
    // in the same write that lands the list the next toggle reads.
    void FetchList(bool toggled = false);
    // The endpoint's answer; nullopt for none, a failed call included.
    std::optional<std::string> Call(const std::string& method, const nlohmann::json& payload);

    plugins::ClientApi* api_;
    plugins::HostUi* ui_;
    mutable std::mutex mu_;
    std::vector<McpServerStatus> servers_;
    std::uint64_t generation_ = 0;
    std::string status_;
    std::string pending_;
    std::string action_error_;
    // Last: destroyed first, while everything its tasks touch still exists.
    // Its thread starts with the first task -- the modal's first open -- not
    // at plugin load.
    plugins::TaskWorker worker_{"mcp-view"};
};

class McpPickerView final : public plugins::View {
public:
    // `widgets`: the host's kit (non-null; host-owned).
    McpPickerView(plugins::ClientApi* api, const plugins::WidgetKit* widgets,
                  plugins::HostUi* ui = nullptr);

    const plugins::ViewSpec& spec() const override;
    ftxui::Component component() override;
    void OnTheme(const client::Theme& theme) override { theme_ = theme; }
    // A fresh open, a fresh filter (the session and selection pickers'
    // rule): the component is built once, so its memory is reset here.
    void OnShow() const override {
        *memory_ = client::MenuMemory{};
        feed_->Refresh();
    }

private:
    std::shared_ptr<McpFeed> feed_;
    // The filter and cursor, shared with the component.
    std::shared_ptr<client::MenuMemory> memory_ = std::make_shared<client::MenuMemory>();
    const plugins::WidgetKit* widgets_;
    plugins::HostUi* ui_;
    client::Theme theme_;
};

}  // namespace minimal::mcp_view
