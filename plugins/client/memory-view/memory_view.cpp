#include "memory_view.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <system_error>
#include <sstream>
#include <string>
#include <utility>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/terminal.hpp>
#include <ftxui/util/autoreset.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/json_fields.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/logger.hpp"
#include "policy.hpp"

namespace minimal::memory_view {
namespace {

constexpr const char* kServerPlugin = "memory";

enum class Mode { kList, kEntry, kConfirm };

// A body line drawn from its `skip`th wrapped row on (clamped to its last),
// reporting in `rows` how many rows it wraps into at the width it got. The
// body scrolls by source line; a line taller than the window -- a long
// paragraph -- would otherwise keep its tail out of reach.
class SkipRows final : public ftxui::Node {
public:
    SkipRows(ftxui::Element line, int skip, std::shared_ptr<int> rows)
        : ftxui::Node(ftxui::unpack(std::move(line))), skip_(skip), rows_(std::move(rows)) {}

    void ComputeRequirement() override {
        Node::ComputeRequirement();
        requirement_ = children_[0]->requirement();
        const int total = std::max(1, requirement_.min_y);
        *rows_ = total;
        shown_skip_ = std::clamp(skip_, 0, total - 1);
        requirement_.min_y = total - shown_skip_;
    }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        ftxui::Box child = box;
        child.y_min = box.y_min - shown_skip_;
        children_[0]->SetBox(child);
    }

    void Render(ftxui::Screen& screen) override {
        const ftxui::AutoReset<ftxui::Box> stencil(&screen.stencil,
                                                   ftxui::Box::Intersection(box_, screen.stencil));
        children_[0]->Render(screen);
    }

private:
    int skip_;
    int shown_skip_ = 0;
    std::shared_ptr<int> rows_;
};

// One component, three modes. The list is the kit's filterable menu, rebuilt
// in place when the feed has a newer snapshot (render-time rebuild keeps the
// worker off the UI's objects); the entry and the confirmation are drawn
// here. Escape belongs to the view while an entry or a confirmation is open:
// it steps back instead of closing.
class MemoryViewComponent final : public ftxui::ComponentBase, public client::EscapeAware {
public:
    MemoryViewComponent(std::shared_ptr<MemoryFeed> feed, const plugins::WidgetKit* widgets,
                        const client::Theme* theme, plugins::HostUi* ui)
        : feed_(std::move(feed)), widgets_(widgets), theme_(theme), ui_(ui) {}

    // In the list too while a filter is typed: the menu clears it first,
    // like every other picker, rather than the host closing the view.
    bool WantsEscape() const override {
        return mode_ != Mode::kList || (memory_ && !memory_->filter.empty());
    }

    ftxui::Element OnRender() override {
        RebuildIfStale();
        switch (mode_) {
            case Mode::kEntry: return RenderEntry();
            case Mode::kConfirm: return RenderConfirm();
            case Mode::kList: break;
        }
        return menu_->Render();
    }

    bool OnEvent(ftxui::Event event) override {
        RebuildIfStale();
        switch (mode_) {
            case Mode::kEntry: return EntryEvent(event);
            case Mode::kConfirm: return ConfirmEvent(event);
            case Mode::kList: break;
        }
        return menu_->OnEvent(event);
    }

    bool Focusable() const override { return true; }

private:
    void RebuildIfStale() {
        bool reopened = false;
        // Reopened: back to the list. The component outlives a close, and a
        // reopen landed in the entry -- or the delete confirmation -- left up.
        if (const auto opens = feed_->opens(); opens != seen_opens_) {
            seen_opens_ = opens;
            mode_ = Mode::kList;
            scroll_ = 0;
            row_skip_ = 0;
            // And a fresh list: the last open's filter hid entries the
            // reopen did not mention.
            memory_->filter.clear();
            memory_->selected_id.clear();
            reopened = true;
        }
        const auto generation = feed_->generation();
        if (menu_ && generation == built_generation_ && !reopened) return;
        built_generation_ = generation;
        const auto listing = feed_->listing();
        const std::string status = feed_->status();
        const Listing data = listing.value_or(Listing{});
        auto build_rows = [data](const std::string& filter) { return BuildRows(data, filter); };
        // The note (no project, an untrusted one's entries left out) leads
        // the footer, which wraps: flush right on the filter line it was the
        // first thing a narrow terminal clipped, and the short list it
        // explains went unexplained.
        // No listing (loading, failed): no note -- an empty Listing reads
        // as "no project", which says nothing true about this session.
        const std::string note = listing ? ListNote(data) : std::string();
        client::FilterableMenuSpec spec{
            .window_title = listing ? ListTitle(data) : "memory",
            .hint_line = (note.empty() ? std::string() : " " + note + "  ·  ") +
                         " enter: view  ·  ctrl+d: delete  ·  esc: close",
            .empty_message = data.entries.empty() ? " (nothing saved)" : " (no entry matches)",
        };
        spec.status = {status == "loading", status == "loading" ? "" : status, memory_};
        client::FilterableMenuCallbacks callbacks{
            .on_select =
                [this](const client::MenuRow& row) {
                    if (const auto key = KeyFromRowId(row.id)) {
                        key_ = *key;
                        scroll_ = 0;
                        row_skip_ = 0;
                        feed_->Open(*key);
                        mode_ = Mode::kEntry;
                    }
                },
            .on_close =
                [ui = ui_] {
                    if (ui != nullptr) ui->CloseView(kViewId);
                },
            .on_extra_key =
                [this](const ftxui::Event& event, const client::MenuContext& ctx,
                       const std::function<void()>&) {
                    if (event != ftxui::Event::CtrlD) return false;
                    if (ctx.selected < 0) return true;   // nothing selectable
                    if (const auto key = KeyFromRowId(ctx.rows[ctx.selected].id)) {
                        key_ = *key;
                        back_ = Mode::kList;
                        mode_ = Mode::kConfirm;
                    }
                    return true;
                },
        };
        if (menu_) DetachAllChildren();
        menu_ = widgets_->FilterableMenuModal(build_rows, spec, callbacks, *theme_);
        Add(menu_);
    }

    // The opened entry, once the feed has the one asked for.
    std::optional<EntryDetail> OpenedEntry() const {
        auto entry = feed_->entry();
        if (!entry || entry->summary.name != key_.name || entry->summary.type != key_.type ||
            entry->summary.scope != key_.scope) {
            return std::nullopt;
        }
        return entry;
    }

    ftxui::Element RenderEntry() {
        using namespace ftxui;
        const client::Theme& theme = *theme_;
        const Decorator muted = client::Muted(theme);
        const auto entry = OpenedEntry();
        std::string title = client::StripControlChars(key_.name);
        Elements rows;
        Elements pinned;
        if (!entry) {
            // A failure in the error role: muted, it read as still loading.
            const std::string status = feed_->entry_status();
            rows.push_back(status.empty()
                               ? text(" (loading...)") | muted
                               : paragraph(" " + status) | color(theme.ColorFor("error")));
        } else {
            const EntrySummary& s = entry->summary;
            title = client::StripControlChars(s.name) + " · " + s.type + ", " + s.scope +
                    (s.pinned ? ", pinned" : "") + " · " + std::to_string(s.tokens) + " tokens";
            rows.push_back(paragraph(client::StripControlChars(
                               s.error.empty() ? s.description : "unreadable: " + s.error)) |
                           bold);
            rows.push_back(widgets_->ModalRule(theme));
            // Split once per body, not per frame; and only what a screen can
            // show from the scroll position is laid out.
            if (entry->body != split_source_) {
                split_source_ = entry->body;
                split_lines_.clear();
                // Split first, then strip each line: stripping drops the
                // newlines too, and the whole body became one line.
                std::istringstream lines(entry->body);
                // Tabs expanded first: stripped as control characters, the
                // indentation of saved code or markdown was lost.
                for (std::string line; std::getline(lines, line);) {
                    split_lines_.push_back(client::StripControlChars(client::ExpandTabs(line)));
                }
            }
            const auto& body = split_lines_;
            line_count_ = static_cast<int>(body.size());
            scroll_ = std::clamp(scroll_, 0, std::max(0, line_count_ - 1));
            const std::size_t visible =
                static_cast<std::size_t>(std::max(1, ftxui::Terminal::Size().dimy));
            const std::size_t first = static_cast<std::size_t>(scroll_);
            for (std::size_t i = first; i < body.size() && i - first < visible; ++i) {
                Element line = paragraph(body[i].empty() ? " " : body[i]);
                if (i == first) {
                    line = std::make_shared<SkipRows>(std::move(line), row_skip_, top_line_rows_);
                }
                rows.push_back(std::move(line));
            }
            pinned.push_back(text(client::StripControlChars(entry->path)) | muted);
        }
        // Delete only offered for an entry on screen: still loading, or
        // failed to load, there is nothing shown to confirm the delete of.
        return widgets_->ModalFrame(theme, title, std::move(rows), std::move(pinned),
                                    entry ? "↑↓ pgup/pgdn: scroll  ·  d: delete  ·  esc: back"
                                          : "esc: back",
                                    client::ModalAccent::Focus);
    }

    bool EntryEvent(const ftxui::Event& event) {
        using ftxui::Event;
        if (event == Event::Escape || event == Event::Backspace || event == Event::ArrowLeft) {
            mode_ = Mode::kList;
            return true;
        }
        if (event == Event::Character('d') && OpenedEntry()) {
            back_ = Mode::kEntry;
            mode_ = Mode::kConfirm;
            return true;
        }
        // A row at a time through the top line's wrapped rows, then on to
        // the next line; pages step whole lines.
        const int last_line = std::max(0, line_count_ - 1);
        if (event == Event::ArrowDown) {
            if (row_skip_ + 1 < *top_line_rows_) {
                ++row_skip_;
            } else if (scroll_ < last_line) {
                ++scroll_;
                row_skip_ = 0;
            }
        }
        if (event == Event::ArrowUp) {
            if (row_skip_ > 0) {
                row_skip_ = std::min(row_skip_, *top_line_rows_) - 1;
            } else {
                scroll_ = std::max(0, scroll_ - 1);
            }
        }
        if (event == Event::PageDown) {
            scroll_ = std::min(scroll_ + kPageLines, last_line);
            row_skip_ = 0;
        }
        if (event == Event::PageUp) {
            scroll_ = std::max(0, scroll_ - kPageLines);
            row_skip_ = 0;
        }
        return !event.is_mouse();  // a modal: keys go nowhere else
    }

    ftxui::Element RenderConfirm() const {
        using namespace ftxui;
        const std::string what = key_.type + " " + client::StripControlChars(key_.name) + " (" +
                                 key_.scope + ")";
        Elements rows{text(" " + what) | bold};
        // The file, when the entry is open (the list rows do not carry it).
        if (const auto entry = OpenedEntry(); entry && !entry->path.empty()) {
            rows.push_back(text(" " + client::StripControlChars(entry->path)));
        }
        rows.push_back(text(" its file is deleted; no future session will see it"));
        return widgets_->ModalFrame(*theme_, "delete memory entry?", std::move(rows), {},
                                    "y: delete  ·  n / esc: cancel", client::ModalAccent::Attention);
    }

    bool ConfirmEvent(const ftxui::Event& event) {
        using ftxui::Event;
        if (event == Event::Character('y') || event == Event::Character('Y')) {
            feed_->Delete(key_);
            mode_ = Mode::kList;
            return true;
        }
        if (event == Event::Character('n') || event == Event::Character('N') ||
            event == Event::Escape) {
            mode_ = back_;
            return true;
        }
        return !event.is_mouse();
    }

    std::shared_ptr<MemoryFeed> feed_;
    const plugins::WidgetKit* widgets_;
    const client::Theme* theme_;
    plugins::HostUi* ui_;
    ftxui::Component menu_;
    std::uint64_t built_generation_ = 0;
    std::uint64_t seen_opens_ = 0;
    // The filter and selection survive a rebuild (a delete's refresh).
    std::shared_ptr<client::MenuMemory> memory_ = std::make_shared<client::MenuMemory>();
    Mode mode_ = Mode::kList;
    Mode back_ = Mode::kList;  // where a cancelled confirmation returns
    EntryKey key_;
    int scroll_ = 0;
    int row_skip_ = 0;   // rows of the top line scrolled past (SkipRows)
    // How many rows the top line wrapped into, as last drawn.
    std::shared_ptr<int> top_line_rows_ = std::make_shared<int>(1);
    int line_count_ = 0;
    // The open entry's body split into lines, and the body it was split from.
    std::string split_source_;
    std::vector<std::string> split_lines_;
};

}  // namespace

// --- feed -----------------------------------------------------------------------

MemoryFeed::MemoryFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, plugins::HostUi* ui)
    : api_(api), focus_(focus), ui_(ui) {}

MemoryFeed::~MemoryFeed() = default;

std::string MemoryFeed::Payload(const std::string& session_id, const EntryKey* key) const {
    nlohmann::json payload{{"session_id", session_id}};
    // A tab without a session yet: the project its session will start in.
    if (session_id.empty()) {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        if (!ec) payload["project_root"] = cwd.string();
    }
    if (key != nullptr) {
        payload["name"] = key->name;
        payload["type"] = key->type;
        payload["scope"] = key->scope;
    }
    // Replace, not throw: a non-UTF-8 working directory threw out of the
    // worker task and the view stayed "loading" for good.
    return payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void MemoryFeed::Refresh() {
    const std::string session = focus_ != nullptr ? focus_->FocusedSessionId() : std::string();
    std::uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // Another session's entries are not this one's, even for the moment
        // its answer takes -- its listing, its opened entry (and any get
        // still out for it), its failed delete.
        if (session != session_id_) {
            listing_.reset();
            entry_.reset();
            entry_status_.clear();
            ++entry_seq_;
            delete_error_.clear();
        }
        session_id_ = session;
        if (!listing_) status_ = "loading";
        ++generation_;
        ++opens_;
        seq = ++list_seq_;
    }
    worker_.Post([this, session, seq] { FetchList(session, seq); });
}

void MemoryFeed::Open(const EntryKey& key) {
    std::string session;
    std::uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        session = session_id_;
        entry_.reset();
        entry_status_.clear();
        seq = ++entry_seq_;
    }
    worker_.Post([this, session, key, seq] {
        const auto answer = api_->PluginCall(kServerPlugin, "get", Payload(session, &key));
        auto entry = answer ? ParseEntry(*answer) : std::nullopt;
        std::string failure;
        if (!entry) {
            failure = "memory plugin unavailable";
            if (answer) {
                // The endpoint's own reason ("no such entry", an unknown
                // method on an older server), not a guess at one.
                const auto doc = nlohmann::json::parse(*answer, nullptr, false);
                const std::string reason =
                    client::StripControlChars(client::FieldOr(doc, "error", ""));
                failure = reason.empty() ? "bad answer from the memory plugin"
                                         : "could not open: " + reason;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            // A newer open (another entry, another session's) owns the
            // entry slot and the status now: this answer is for nothing on
            // screen.
            if (seq != entry_seq_) return;
            entry_ = std::move(entry);
            if (!entry_) entry_status_ = failure;
        }
        if (ui_ != nullptr) ui_->RequestRedraw();
    });
}

void MemoryFeed::Delete(const EntryKey& key) {
    std::string session;
    std::uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        session = session_id_;
        seq = ++list_seq_;  // the refetch below is this list's newest request
    }
    worker_.Post([this, session, key, seq] {
        const auto answer = api_->PluginCall(kServerPlugin, "delete", Payload(session, &key));
        std::string error;
        if (!answer) {
            error = "delete failed: memory plugin unavailable";
        } else if (const auto doc = nlohmann::json::parse(*answer, nullptr, false);
                   !doc.is_object() || !client::FieldOr(doc, "ok", false)) {
            error = "delete failed: " +
                    (doc.is_object()
                         ? client::StripControlChars(client::FieldOr(doc, "error", "unknown error"))
                         : std::string("bad answer"));
        }
        // The error rides the next list written -- this refetch's, or a
        // refresh's that superseded it -- in its own write and repaint: set
        // after the refetch, it was never painted; carried by it alone, a
        // refresh first dropped it.
        {
            std::lock_guard<std::mutex> lock(mu_);
            // A success clears nothing: an earlier delete's failure may be
            // waiting for the list this one's refetch writes.
            if (session == session_id_ && !error.empty()) delete_error_ = error;
        }
        FetchList(session, seq);
    });
}

void MemoryFeed::FetchList(const std::string& session_id, std::uint64_t seq) {
    const auto answer = api_->PluginCall(kServerPlugin, "list", Payload(session_id, nullptr));
    auto listing = answer ? ParseListing(*answer) : std::nullopt;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // A newer list request (another session focused, a later refresh)
        // supersedes this answer: written, it would show this session's
        // entries under the newer one until that answer landed.
        if (seq != list_seq_) return;
        const std::string error = std::exchange(delete_error_, {});
        if (listing) {
            listing_ = std::move(listing);
            status_ = error;
        } else {
            // No answer: the server-side memory plugin is disabled or absent.
            // Say so rather than showing an empty, healthy list -- or the
            // last one, which may be another session's.
            listing_.reset();
            status_ = error.empty() ? std::string("memory plugin unavailable") : error;
        }
        ++generation_;
    }
    if (ui_ != nullptr) ui_->RequestRedraw();  // outside mu_: host code
}

std::uint64_t MemoryFeed::generation() const {
    std::lock_guard<std::mutex> lock(mu_);
    return generation_;
}

std::optional<Listing> MemoryFeed::listing() const {
    std::lock_guard<std::mutex> lock(mu_);
    return listing_;
}

std::optional<EntryDetail> MemoryFeed::entry() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entry_;
}

std::string MemoryFeed::status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

std::uint64_t MemoryFeed::opens() const {
    std::lock_guard<std::mutex> lock(mu_);
    return opens_;
}

std::string MemoryFeed::entry_status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entry_status_;
}

// --- view -----------------------------------------------------------------------

MemoryView::MemoryView(plugins::ClientApi* api, plugins::FocusProvider* focus,
                       const plugins::WidgetKit* widgets, plugins::HostUi* ui)
    : feed_(std::make_shared<MemoryFeed>(api, focus, ui)), widgets_(widgets), ui_(ui) {}

const plugins::ViewSpec& MemoryView::spec() const {
    static const plugins::ViewSpec kSpec{kViewId, "memory", plugins::ViewPlacement::Modal};
    return kSpec;
}

ftxui::Component MemoryView::component() { return MakeComponent(feed_, widgets_, &theme_, ui_); }

ftxui::Component MemoryView::MakeComponent(std::shared_ptr<MemoryFeed> feed,
                                           const plugins::WidgetKit* widgets,
                                           const client::Theme* theme, plugins::HostUi* ui) {
    return ftxui::Make<MemoryViewComponent>(std::move(feed), widgets, theme, ui);
}

}  // namespace minimal::memory_view
