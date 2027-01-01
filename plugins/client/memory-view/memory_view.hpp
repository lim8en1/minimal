#pragma once

// The memory view: a Modal plugin view with id "memory" -- the view_hint the
// server-side memory plugin's bare `/memory` answers with. Over that plugin's
// endpoint ("memory.endpoint": list, get, delete) for the focused session's
// project:
//
//   list   budget use in the title; one row per entry (type, scope, pin,
//          name, description; tokens and a body preview muted). Type to
//          filter. Enter opens the entry, ctrl+d deletes.
//   entry  the full text, scrollable (↑↓, pgup/pgdn); d deletes; esc back.
//   delete a confirmation naming the entry (and its file, from the entry
//          view); y deletes, n/esc cancels.
//
// Every PluginCall runs on the feed's worker thread -- the UI thread never
// blocks on the server. OnShow queues a fresh fetch; the component rebuilds
// its list at render time when a newer snapshot has landed.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <ftxui/component/component.hpp>

#include "memory_view_model.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/task_worker.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"

namespace minimal::memory_view {

namespace plugins = minimal::client::plugins;

inline constexpr const char* kViewId = "memory";

// The data half: the worker, its queue, the latest list and opened entry.
class MemoryFeed {
public:
    // `focus` names the session whose project the list is for; `ui` is asked
    // for a repaint whenever a fetch lands. Either may be null (a test host).
    MemoryFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, plugins::HostUi* ui);
    ~MemoryFeed();

    void Refresh();                      // UI thread: captures the focused session
    void Open(const EntryKey& key);      // fetches one entry's full text
    void Delete(const EntryKey& key);    // then refreshes the list

    std::uint64_t generation() const;    // bumped per landed list
    std::uint64_t opens() const;         // bumped per Refresh: each open of the view
    std::optional<Listing> listing() const;
    std::optional<EntryDetail> entry() const;
    std::string status() const;          // the list's: "" | "loading" | an error line
    // Why the opened entry is not there: "" while its get is out.
    std::string entry_status() const;

private:
    // Writes only while `seq` is the newest list request; a failed delete's
    // error (`delete_error_`) is the status it leaves.
    void FetchList(const std::string& session_id, std::uint64_t seq);
    std::string Payload(const std::string& session_id, const EntryKey* key) const;

    plugins::ClientApi* api_;
    plugins::FocusProvider* focus_;
    plugins::HostUi* ui_;
    mutable std::mutex mu_;
    std::string session_id_;
    std::optional<Listing> listing_;
    std::optional<EntryDetail> entry_;
    std::uint64_t generation_ = 0;
    std::uint64_t opens_ = 0;
    // The newest list / get request: an answer to an older one is dropped.
    std::uint64_t list_seq_ = 0;
    std::uint64_t entry_seq_ = 0;
    std::string delete_error_;  // a failed delete's, for the next list written
    std::string status_;
    // The entry's own: an open that failed is no state of the list's (the
    // list's menu bakes its status in, and kept the entry's error).
    std::string entry_status_;
    // Last: destroyed first, while everything its tasks touch still exists.
    // Its thread starts with the first task -- the modal's first open -- not
    // at plugin load.
    plugins::TaskWorker worker_{"memory-view"};
};

class MemoryView final : public plugins::View {
public:
    MemoryView(plugins::ClientApi* api, plugins::FocusProvider* focus,
               const plugins::WidgetKit* widgets, plugins::HostUi* ui);

    const plugins::ViewSpec& spec() const override;
    ftxui::Component component() override;
    void OnTheme(const client::Theme& theme) override { theme_ = theme; }
    void OnShow() const override { feed_->Refresh(); }

    // The component over a given feed (tests).
    static ftxui::Component MakeComponent(std::shared_ptr<MemoryFeed> feed,
                                          const plugins::WidgetKit* widgets,
                                          const client::Theme* theme, plugins::HostUi* ui);

private:
    std::shared_ptr<MemoryFeed> feed_;
    const plugins::WidgetKit* widgets_;
    plugins::HostUi* ui_;
    client::Theme theme_;
};

}  // namespace minimal::memory_view
