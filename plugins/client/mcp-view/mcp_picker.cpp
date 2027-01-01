#include "mcp_picker.hpp"

#include <optional>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/json_fields.hpp"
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
                       const client::Theme* theme, plugins::HostUi* ui,
                       std::shared_ptr<client::MenuMemory> memory)
        : feed_(std::move(feed)), widgets_(widgets), theme_(theme), ui_(ui),
          memory_(std::move(memory)) {}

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
        // Both when both failed: a toggle's refusal is not hidden by its
        // refetch failing too.
        std::string error = loading ? std::string() : status;
        if (!action_error.empty()) error = error.empty() ? action_error : action_error + "; " + error;
        spec.status = {loading, error, memory_};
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
    // The filter and cursor, kept across the rebuild every landed fetch
    // makes (the view resets it per open).
    std::shared_ptr<client::MenuMemory> memory_;
};

}  // namespace

McpFeed::McpFeed(plugins::ClientApi* api, plugins::HostUi* ui) : api_(api), ui_(ui) {}

McpFeed::~McpFeed() = default;

void McpFeed::Refresh() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        // Loading even over a cached list: the rows on screen are the last
        // open's until the fresh answer lands.
        status_ = "loading";
        action_error_.clear();
        ++generation_;
    }
    worker_.Post([this] { FetchList(); });
}

void McpFeed::Toggle(const std::string& name) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        // One at a time, until the refetch lands: the flag the next toggle
        // flips must be the one this toggle left.
        if (!pending_.empty()) return;
        pending_ = name;
        action_error_.clear();
        ++generation_;
    }
    worker_.Post([this, name] {
        // Read here, not at Enter: a fetch queued ahead of this task may
        // have landed a newer flag since.
        std::optional<bool> enabled;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& server : servers_) {
                if (server.name == name) enabled = server.enabled;
            }
        }
        std::string failure;
        std::optional<std::string> answer;
        if (!enabled) {
            failure = "no longer listed";
        } else {
            answer = Call("set_enabled", nlohmann::json{{"name", name}, {"enabled", !*enabled}});
            if (!answer) failure = "no answer";
        }
        if (answer) {
            const auto doc = nlohmann::json::parse(*answer, nullptr, false);
            if (!doc.is_object()) {
                failure = "bad answer";
            } else if (!client::FieldOr(doc, "ok", false)) {
                // Typed reads: json::value() threw on a mistyped field, before
                // `pending_` cleared, and every later toggle was refused.
                failure = client::FieldOr(doc, "error", "");
                if (failure.empty()) failure = "refused";
            }
        }
        if (!failure.empty()) {
            common::DefaultLogger().warn("mcp toggle for '{}' failed: {}", name, failure);
        }
        if (!failure.empty()) {
            std::lock_guard<std::mutex> lock(mu_);
            // Gone from the list: no flag says which way it was going.
            const std::string verb =
                !enabled ? "toggle " : (*enabled ? "disable " : "enable ");
            action_error_ = OneLine("could not " + verb + name + ": " + failure);
        }
        FetchList(/*toggled=*/true);
    });
}

std::optional<std::string> McpFeed::Call(const std::string& method, const nlohmann::json& payload) {
    // Never throws: a throw out of the toggle's task skipped the refetch
    // that clears `pending_`, and every later toggle was refused.
    try {
        return api_->PluginCall(kServerPlugin, method,
                                payload.dump(-1, ' ', false,
                                             nlohmann::json::error_handler_t::replace));
    } catch (...) {
        return std::nullopt;
    }
}

void McpFeed::FetchList(bool toggled) {
    const auto answer = Call("list", nlohmann::json::object());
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
            status_ = answer ? "mcp plugin sent an unreadable list" : "mcp plugin unavailable";
        }
        if (toggled) pending_.clear();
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
    return ftxui::Make<McpPickerComponent>(feed_, widgets_, &theme_, ui_, memory_);
}

}  // namespace minimal::mcp_view
