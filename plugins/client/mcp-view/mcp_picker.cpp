#include "mcp_picker.hpp"

#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/common/logger.hpp"

namespace minimal::mcp_view {

namespace {

constexpr const char* kServerPlugin = "mcp";

// Holds the current menu, rebuilt in place whenever the feed has a newer
// snapshot. Render-time rebuild keeps the worker off the UI's objects: the
// worker only publishes data, this component (UI thread) turns it into rows.
//
// EscapeAware: while a filter is typed Escape is the menu's (it clears the
// filter first, like every other picker) rather than the host closing the
// view with the search in it.
class McpPickerComponent final : public ftxui::ComponentBase, public client::EscapeAware {
public:
    McpPickerComponent(std::shared_ptr<McpFeed> feed, const plugins::WidgetKit* widgets,
                       const client::Theme* theme, plugins::HostUi* ui)
        : feed_(std::move(feed)), widgets_(widgets), theme_(theme), ui_(ui) {}

    bool WantsEscape() const override { return !memory_->filter.empty(); }

    ftxui::Element OnRender() override {
        RebuildIfStale();
        return menu_->Render();
    }

    bool OnEvent(ftxui::Event event) override {
        RebuildIfStale();
        return menu_->OnEvent(event);
    }

private:
    void RebuildIfStale() {
        const auto generation = feed_->generation();
        if (menu_ && generation == built_generation_) return;
        built_generation_ = generation;
        auto servers = feed_->snapshot();
        const std::string status = feed_->status();
        const std::string pending = feed_->pending();
        auto build_rows = [servers, pending](const std::string& filter) {
            std::vector<client::MenuRow> rows;
            for (const auto& row : BuildMcpPickerRows(servers, filter)) {
                // A toggle in flight says so: nothing on screen changed
                // until the re-fetch landed.
                rows.push_back({row.name == pending ? row.label + "  · switching..." : row.label,
                                row.name, /*header=*/false});
            }
            return rows;
        };
        client::FilterableMenuSpec spec{
            .window_title = "mcp servers",
            .hint_line = " enter: enable/disable  ·  esc: close",
            .empty_message = servers.empty() ? " (no mcp servers configured)"
                                             : " (no server matches)",
        };
        // A failed fetch or toggle is the menu's error, in the error color
        // above the rows -- not a muted suffix on the filter line (clipped
        // first on a narrow terminal), and not only a log line.
        const bool loading = status == "loading";
        const std::string action_error = feed_->action_error();
        spec.status = {loading, !loading && !status.empty() ? status : action_error, memory_};
        client::FilterableMenuCallbacks callbacks{
            .on_select =
                [feed = feed_](const client::MenuRow& row) {
                    if (!row.header && !row.id.empty()) feed->Toggle(row.id);
                },
            // The host closes plugin modals on Escape before this sees it; a
            // close the menu itself decides on goes through the host seam.
            .on_close =
                [ui = ui_] {
                    if (ui != nullptr) ui->CloseView("mcp");
                },
        };
        if (menu_) DetachAllChildren();
        menu_ = widgets_->FilterableMenuModal(build_rows, spec, callbacks, *theme_);
        Add(menu_);
    }

    std::shared_ptr<McpFeed> feed_;
    const plugins::WidgetKit* widgets_;
    const client::Theme* theme_;
    plugins::HostUi* ui_;
    ftxui::Component menu_;
    std::uint64_t built_generation_ = 0;
    // The filter and cursor, kept across the rebuild every landed fetch makes.
    std::shared_ptr<client::MenuMemory> memory_ = std::make_shared<client::MenuMemory>();
};

}  // namespace

McpFeed::McpFeed(plugins::ClientApi* api, plugins::HostUi* ui)
    : api_(api), ui_(ui), worker_([this] { Run(); }) {}

McpFeed::~McpFeed() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void McpFeed::Post(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
}

void McpFeed::Run() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
            if (stop_) return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        try {
            task();
        } catch (const std::exception& e) {
            common::DefaultLogger().warn("mcp-view: {}", e.what());
        }
    }
}

void McpFeed::Refresh() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (servers_.empty()) status_ = "loading";
        action_error_.clear();
        ++generation_;
    }
    Post([this] { FetchList(); });
}

void McpFeed::Toggle(const std::string& name) {
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!pending_.empty()) return;   // one at a time: the list is a snapshot
        for (const auto& server : servers_) {
            if (server.name == name) enabled = server.enabled;
        }
        pending_ = name;
        action_error_.clear();
        ++generation_;
    }
    Post([this, name, enabled] {
        const auto answer = api_->PluginCall(
            kServerPlugin, "set_enabled",
            nlohmann::json{{"name", name}, {"enabled", !enabled}}.dump());
        std::string failure;
        if (!answer) {
            failure = "no answer";
        } else if (const auto doc = nlohmann::json::parse(*answer, nullptr, false);
                   doc.is_object() && !doc.value("ok", false)) {
            failure = doc.value("error", std::string("refused"));
        }
        if (!failure.empty()) {
            common::DefaultLogger().warn("mcp toggle for '{}' failed: {}", name, failure);
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            pending_.clear();
            if (!failure.empty()) {
                action_error_ =
                    "could not " + std::string(enabled ? "disable " : "enable ") + name + ": " + failure;
            }
        }
        FetchList();
    });
}

void McpFeed::FetchList() {
    const auto answer = api_->PluginCall(kServerPlugin, "list", "{}");
    auto servers = answer ? ParseServerList(*answer) : std::nullopt;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (servers) {
            servers_ = std::move(*servers);
            status_.clear();
        } else {
            // No answer: the server-side mcp plugin is disabled or absent (or
            // the call failed). Say so rather than showing an empty, healthy
            // list -- or the last one: Enter on a stale row toggled a server
            // by a snapshot nothing vouches for any more.
            servers_.clear();
            status_ = "mcp plugin unavailable";
        }
        ++generation_;
    }
    if (ui_ != nullptr) ui_->RequestRedraw();   // outside mu_: host code
}

std::uint64_t McpFeed::generation() const {
    std::lock_guard<std::mutex> lock(mu_);
    return generation_;
}

std::vector<McpServerStatus> McpFeed::snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return servers_;
}

std::string McpFeed::status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

std::string McpFeed::pending() const {
    std::lock_guard<std::mutex> lock(mu_);
    return pending_;
}

std::string McpFeed::action_error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return action_error_;
}

McpPickerView::McpPickerView(plugins::ClientApi* api, const plugins::WidgetKit* widgets,
                             plugins::HostUi* ui)
    : feed_(std::make_shared<McpFeed>(api, ui)), widgets_(widgets), ui_(ui) {}

const plugins::ViewSpec& McpPickerView::spec() const {
    static const plugins::ViewSpec kSpec{"mcp", "mcp servers", plugins::ViewPlacement::Modal};
    return kSpec;
}

ftxui::Component McpPickerView::component() {
    return ftxui::Make<McpPickerComponent>(feed_, widgets_, &theme_, ui_);
}

}  // namespace minimal::mcp_view
