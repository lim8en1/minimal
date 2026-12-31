#pragma once

// chat-view -- the chat as the TUI's body (registries.hpp ChatSurface): one
// ChatView per tab, fed the tab's ChatFrame each frame, its live markdown
// streams kept here, the chat.* key actions and mouse handled here, and the
// fold preferences shared by every tab and kept across restarts.

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "chat_view.hpp"
#include "clipboard.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/prompt_editor.hpp"
#include "minimal/client/sdk/chat.hpp"
#include "minimal/client/sdk/views.hpp"

namespace minimal::client::chat_view {

namespace plugins = minimal::client::plugins;

class Pane;

// The row above the chat while it shows a member other than its unit's root
// (ChatFrame::breadcrumb): the root first, the shown member last and bold.
// On a narrow pane the way there is cut, never the shown member.
ftxui::Element BreadcrumbRow(const plugins::MemberPath& path, const Theme& theme);
class Surface;

// The plugin's one Surface, for its /copy command: the two register through
// different hooks (the command's runs first), so they meet here. Null until
// the surface registers, and again once it is gone.
struct SurfaceLink {
    Surface* surface = nullptr;
};

// The plugin's config (client-plugins.d/chat-view.json): the fold a session starts with,
// until a toggle (chat.toggle_thinking_fold / chat.toggle_tool_fold) saves
// its own. "auto" (the kind's default), "expanded" or "collapsed".
struct SurfaceConfig {
    int fold_thinking = kFoldDefaultAuto;
    int fold_tools = kFoldDefaultAuto;
};
SurfaceConfig ParseSurfaceConfig(const nlohmann::json& config);

class Surface final : public plugins::ChatSurface {
public:
    // Puts text on the clipboard (clipboard.hpp); a test passes its own, so
    // no test touches the real one.
    using CopyFn = std::function<ClipboardResult(const std::string& text)>;

    // `ui` (may be null: nothing persisted, no terminal) keeps the fold
    // toggles and carries the OSC 52 copy; `link` (may be null) is pointed at
    // this surface for its lifetime; `copy` empty means the real clipboard.
    Surface(SurfaceConfig config, plugins::HostUi* ui, std::shared_ptr<SurfaceLink> link = nullptr,
            CopyFn copy = {});
    ~Surface() override;
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    std::vector<plugins::DeclaredAction> Actions() const override;
    std::unique_ptr<plugins::ChatPane> Make(plugins::ChatHost& host, const std::string& tab_id,
                                            const Theme& theme) override;

    // Pane bookkeeping and the shared fold preference.
    void Attach(Pane* pane);
    void Detach(Pane* pane);
    // The focused tab now shows pane `view_id` (TabInfo::view_id; "" when no
    // tab is focused, and a sessionless tab's names no pane): every other
    // pane drops what it has drawn (Pane::Hide) -- core draws only the
    // focused tab's.
    void ShowOnly(const std::string& view_id);
    void ToggleFold(Pane& origin, bool thinking);
    // Pane `tab_id`'s (core's view id, TabInfo::view_id); null before its
    // first frame.
    Pane* PaneFor(const std::string& tab_id) const;
    int fold_thinking() const {
        LoadSavedFolds();
        return fold_thinking_;
    }
    int fold_tools() const {
        LoadSavedFolds();
        return fold_tools_;
    }
    ClipboardResult Copy(const std::string& text) const { return copy_(text); }

private:
    // The saved toggles, read on the first fold read rather than at plugin
    // registration: nothing needs them before the first pane, and the
    // registration hook runs on the startup path. UI thread only.
    void LoadSavedFolds() const;

    plugins::HostUi* ui_;
    CopyFn copy_;
    std::shared_ptr<SurfaceLink> link_;
    SurfaceConfig config_;   // as configured: what a saved toggle was made over
    mutable int fold_thinking_;
    mutable int fold_tools_;
    mutable bool folds_loaded_ = false;
    std::vector<Pane*> panes_;
};

class Pane final : public plugins::ChatPane {
public:
    Pane(Surface& surface, plugins::ChatHost& host, std::string tab_id, const Theme& theme);
    ~Pane() override;

    ftxui::Element Render(const plugins::ChatFrame& frame) override;
    void OnAction(std::string_view action) override;
    bool OnMouse(const ftxui::Event& event) override;
    void OnSubmitted() override;
    // Out of view (Surface::ShowOnly): lets go of what the tab has drawn --
    // the view's rows and the live replies' markdown streams, which the next
    // Render() rebuilds from the frame's text (MaintainStreams replays it).
    void Hide();

    // A transient line on this tab.
    void Notice(const std::string& text);
    // Copies `source` to the clipboard and says how it went, `hint` after;
    // `missing` is the notice when there is nothing to copy.
    void Copy(const std::optional<ChatView::CopySource>& source, const std::string& missing,
              const std::string& hint = "");
    // chat.copy_code / `/copy code [N]`: a fenced code block of what
    // chat.copy would copy -- block `number` (1-based), or with none the
    // first, then the next on each repeat over the same text.
    void CopyCode(std::optional<std::size_t> number);
    ChatView& view() { return view_; }
    const std::string& tab_id() const { return tab_id_; }
    // Test seam: the live text segments' markdown streams held.
    std::size_t live_stream_count_for_test() const { return streams_.size(); }

private:
    // The live text segments' markdown streams: one per segment id, fed its
    // new text, finalized when its block ends, dropped with the segment.
    void MaintainStreams(const plugins::ChatFrame& frame);

    Surface& surface_;
    plugins::ChatHost& host_;
    std::string tab_id_;
    const Theme& theme_;
    ChatView view_;
    std::vector<LiveTextStreamSlot> streams_;
    // The last chat.copy_code: which text (its hash) and which block, so a
    // repeat moves on to the next.
    std::optional<std::pair<std::size_t, std::size_t>> code_cycle_;
    // The last left press that did nothing else, and its screen row: the
    // first half of a double-click.
    std::optional<std::pair<std::chrono::steady_clock::time_point, int>> last_click_;
};

// Focus, pushed (the host's Observer): a tab that loses it lets its drawn rows
// go (Surface::ShowOnly). Through the link: the observer hook runs before the
// chat surface's.
class FocusObserver final : public plugins::Observer {
public:
    explicit FocusObserver(std::shared_ptr<SurfaceLink> link) : link_(std::move(link)) {}
    void OnFocusChanged(const plugins::TabInfo& focused) override {
        if (link_ != nullptr && link_->surface != nullptr) link_->surface->ShowOnly(focused.view_id);
    }

private:
    std::shared_ptr<SurfaceLink> link_;
};

// `/copy`: the focused tab's row cursor row (or newest reply) -- chat.copy's
// key as a command; `/copy N`, the N-th newest reply; `/copy code [N]`,
// chat.copy_code's.
class CopyCommand final : public plugins::ClientCommand {
public:
    CopyCommand(std::shared_ptr<SurfaceLink> link, plugins::FocusProvider* focus)
        : link_(std::move(link)), focus_(focus) {}
    std::string_view name() const override { return "copy"; }
    std::string_view summary() const override {
        return "copy the focused row or newest reply (N: the N-th newest; code [N]: a code block)";
    }
    bool runs_beside_turn() const override { return true; }
    bool Run(const std::vector<std::string>& positional, const std::string& raw) override;

private:
    std::shared_ptr<SurfaceLink> link_;
    plugins::FocusProvider* focus_;
};

}  // namespace minimal::client::chat_view
