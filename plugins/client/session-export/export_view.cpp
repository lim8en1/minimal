#include "export_view.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <system_error>
#include <utility>

#include <pwd.h>
#include <unistd.h>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>
#include <ftxui/util/autoreset.hpp>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/common/atomic_write.hpp"
#include "transcript_fetch.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::session_export {

namespace {

std::int64_t NowUnixMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// The path field, scrolled here rather than by the Input's own frame: that
// one centred on the cursor, so a default path longer than the field opened
// cut mid-word at its START ("rivate/tmp/…"). Laid out whole and shown
// through the field's box -- from its start while the cursor is in view
// there, else just far enough right for the cursor -- with a "…" over each
// end that is cut off. `cursor_column`: the cursor's column in the path.
class PathFieldNode : public ftxui::Node {
public:
    PathFieldNode(ftxui::Element input, int path_columns, int cursor_column)
        : ftxui::Node(ftxui::unpack(std::move(input))),
          path_(path_columns),
          // The cursor's cell past the end counts: the Input draws it there.
          content_(path_columns + 1),
          cursor_(std::clamp(cursor_column, 0, path_columns)) {}

    void ComputeRequirement() override { Node::ComputeRequirement(); }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        const int width = box.x_max - box.x_min + 1;
        offset_ = 0;
        // Cut on the left only when the cursor would not be in view from the
        // start (the last cell then shows the "…" for the rest).
        if (content_ > width && cursor_ > width - 2) {
            offset_ = std::min(content_ - width, cursor_ - (width - 2));
        }
        ftxui::Box child = box;
        child.x_min = box.x_min - offset_;
        child.x_max = child.x_min + std::max(content_, width) - 1;
        children_[0]->SetBox(child);
    }

    void Render(ftxui::Screen& screen) override {
        {
            const ftxui::AutoReset<ftxui::Box> stencil(
                &screen.stencil, ftxui::Box::Intersection(box_, screen.stencil));
            children_[0]->Render(screen);
        }
        const int width = box_.x_max - box_.x_min + 1;
        if (width < 2) return;
        const int y = box_.y_min;
        const auto mark = [&](int x) {
            if (!screen.stencil.Contain(x, y)) return;
            // A wide glyph is two cells, the second one empty: the mark must
            // not leave half of one (the line would shift a column).
            if (screen.CellAt(x, y).character.empty() && x > box_.x_min) {
                screen.CellAt(x - 1, y).character = " ";
            }
            screen.CellAt(x, y).character = "…";
            if (x < box_.x_max && screen.CellAt(x + 1, y).character.empty()) {
                screen.CellAt(x + 1, y).character = " ";
            }
        };
        if (offset_ > 0) mark(box_.x_min);
        // Only path cut off on the right: the cursor's empty cell is not.
        if (offset_ + width < path_) mark(box_.x_max);
    }

private:
    int path_;
    int content_;
    int cursor_;
    int offset_ = 0;
};

ftxui::Element PathField(ftxui::Element input, const std::string& path, int cursor) {
    const std::size_t at = static_cast<std::size_t>(
        std::clamp(cursor, 0, static_cast<int>(path.size())));
    return std::make_shared<PathFieldNode>(
        std::move(input), static_cast<int>(client::Utf8ColumnWidth(path)),
        static_cast<int>(client::Utf8ColumnWidth(std::string_view(path).substr(0, at))));
}

// The outcome line wraps as a paragraph does, except that a path -- the
// written file's, too long for a line -- breaks between characters rather
// than running off the frame's right edge (paragraph() breaks at spaces only).
ftxui::Element WrapAnywhere(const std::string& message) {
    ftxui::Elements items;
    std::size_t start = 0;
    while (start <= message.size()) {
        std::size_t end = message.find(' ', start);
        if (end == std::string::npos) end = message.size();
        // A word keeps its following space so a line break falls after it.
        const std::string word =
            message.substr(start, end - start) + (end < message.size() ? " " : "");
        // A path is laid out a glyph per item so it can break anywhere;
        // other words stay whole.
        if (word.find('/') != std::string::npos) {
            for (const auto& glyph : ftxui::Utf8ToGlyphs(word)) items.push_back(ftxui::text(glyph));
        } else if (!word.empty()) {
            items.push_back(ftxui::text(word));
        }
        start = end + 1;
    }
    return ftxui::hflow(std::move(items));
}

// The modal: rebuilt when it is reopened or the transcript it offers
// changes; the form state it edits lives in ExportForm, so a rebuild keeps
// what was typed. Render-time rebuild keeps the worker off the UI's objects
// (the mcp-view shape).
class ExportComponent final : public ftxui::ComponentBase {
public:
    ExportComponent(std::shared_ptr<ExportFeed> feed, std::shared_ptr<ExportForm> form,
                    std::shared_ptr<std::atomic<bool>> stale, plugins::HostUi* ui,
                    const plugins::WidgetKit* widgets, const client::Theme* theme,
                    std::filesystem::path start_dir)
        : feed_(std::move(feed)),
          form_(std::move(form)),
          stale_(std::move(stale)),
          ui_(ui),
          widgets_(widgets),
          theme_(theme),
          start_dir_(std::move(start_dir)) {}

    ftxui::Element OnRender() override {
        Sync();
        return body_->Render();
    }

    bool OnEvent(ftxui::Event event) override {
        Sync();
        // Written: the modal's job is done, and the next key closes it --
        // left open on the path field, a key typed for the prompt edited the
        // name instead.
        if (feed_->exported() && !event.is_mouse() && event != ftxui::Event::Custom) {
            if (ui_ != nullptr) ui_->CloseView(kExportViewId);
            return true;
        }
        if (event == ftxui::Event::Return) {
            Submit();
            return true;
        }
        const bool up = event == ftxui::Event::ArrowUp;
        const bool down = event == ftxui::Event::ArrowDown;
        // The start list follows the cursor: a highlighted row IS the pick,
        // with no separate space to commit it (Radiobox alone selects only
        // on space). At the list's edge the arrow moves focus instead.
        if (radio_ && radio_->Focused() && (up || down) && radio_->OnEvent(event)) {
            radio_->OnEvent(ftxui::Event::Character(" "));
            return true;
        }
        // Focus moves here, not in the container: the single-line Input
        // claims the arrows (and would type a space meant for a checkbox).
        if (up || down) return MoveFocus(up ? -1 : 1, /*wrap=*/false);
        if (event == ftxui::Event::Tab) return MoveFocus(1, /*wrap=*/true);
        if (event == ftxui::Event::TabReverse) return MoveFocus(-1, /*wrap=*/true);
        const ftxui::Component target = body_;
        return target->OnEvent(std::move(event));
    }

    bool Focusable() const override { return true; }
    ftxui::Component ActiveChild() override { return body_; }

private:
    bool MoveFocus(int step, bool wrap) {
        const int count = static_cast<int>(focus_order_.size());
        int at = 0;
        for (int i = 0; i < count; ++i) {
            if (focus_order_[i]->Focused()) at = i;
        }
        // Step over what cannot take focus now (a hidden checkbox); stay put
        // when nothing in that direction can.
        int next = at;
        for (int tries = 0; tries < count; ++tries) {
            int candidate = next + step;
            if (wrap) {
                candidate = (candidate + count) % count;
            } else if (candidate < 0 || candidate >= count) {
                break;
            }
            next = candidate;
            if (focus_order_[next]->Focusable()) {
                focus_order_[next]->TakeFocus();
                return true;
            }
        }
        return true;
    }

    void Sync() {
        auto transcript = feed_->transcript();
        const bool reopened = stale_->exchange(false);
        if (body_ && !reopened && transcript == built_) return;
        built_ = transcript;
        // A load landing mid-edit rebuilds the widgets: keep focus where it was.
        int focused = 0;
        for (int i = 0; !reopened && i < static_cast<int>(focus_order_.size()); ++i) {
            if (focus_order_[i]->Focused()) focused = i;
        }

        auto& form = *form_;
        form.starts = transcript ? BuildStartPoints(*transcript) : std::vector<StartPoint>{};
        form.start_labels.clear();
        for (const auto& start : form.starts) form.start_labels.push_back(start.label);
        if (form.start < 0 || form.start >= static_cast<int>(form.starts.size())) form.start = 0;

        using namespace ftxui;
        InputOption input_option;
        input_option.multiline = false;
        input_option.cursor_position = &form.path_cursor;
        auto input = Input(&form.path, "file path", input_option);
        auto thinking = Checkbox("export thinking", &form.thinking);
        auto tools = Checkbox("export tool calls (and their results)", &form.tool_calls);
        // Shown only while tool calls are exported: hidden, it is out of the
        // focus order too (MoveFocus skips it), so it cannot be flipped blind.
        auto brief = Maybe(Checkbox("  one line per call, as the chat shows it collapsed",
                                    &form.brief_tools),
                           &form.tool_calls);
        Components children{input, thinking, tools, brief};
        radio_ = nullptr;
        if (!form.start_labels.empty()) {
            RadioboxOption radio_option;
            radio_option.entries = &form.start_labels;
            radio_option.selected = &form.start;
            radio_option.focused_entry = form.start;
            radio_ = Radiobox(radio_option);
            children.push_back(radio_);
        }
        focus_order_ = children;
        auto container = Container::Vertical(std::move(children));

        auto body = Renderer(container, [this, input, thinking, tools, brief] {
            const client::Theme& theme = *theme_;
            const Decorator muted = client::Muted(theme);
            Elements rows;
            rows.push_back(text("file") | bold);
            rows.push_back(hbox(
                {text(" "), PathField(input->Render(), form_->path, form_->path_cursor) | flex}));
            rows.push_back(text(" .md: markdown  ·  .txt: plain text  ·  relative to " +
                                start_dir_.string()) |
                           muted);
            rows.push_back(widgets_->ModalRule(theme));
            rows.push_back(thinking->Render());
            rows.push_back(tools->Render());
            if (form_->tool_calls) rows.push_back(brief->Render());
            rows.push_back(widgets_->ModalRule(theme));
            rows.push_back(text("start from") | bold);
            if (radio_) {
                rows.push_back(radio_->Render());
            } else {
                rows.push_back(text(" (waiting for the transcript)") | muted);
            }

            Elements pinned;
            if (const std::string status = feed_->status(); !status.empty()) {
                pinned.push_back(WrapAnywhere(status) |
                                 (feed_->status_is_error() ? color(theme.ColorFor("attention"))
                                                           : muted));
            }
            return widgets_->ModalFrame(
                theme, "export session", std::move(rows), std::move(pinned),
                feed_->exported()
                    ? "any key: close"
                    : "enter: export  ·  tab/↑↓: move  ·  space: toggle  ·  esc: close",
                client::ModalAccent::Focus);
        });

        if (body_) DetachAllChildren();
        body_ = body;
        Add(body_);
        // A fresh open starts on the path: the field most worth a look.
        focus_order_[std::min<std::size_t>(focused, focus_order_.size() - 1)]->TakeFocus();
    }

    void Submit() {
        auto& form = *form_;
        const auto transcript = feed_->transcript();
        if (!transcript) {
            // A load that failed (or a tab with no session) already says
            // why; only a load still under way is "not yet".
            if (!feed_->status_is_error()) feed_->SetStatus("the transcript has not loaded yet", true);
            return;
        }
        const std::filesystem::path path = ResolvePath(form.path, start_dir_);
        if (path.empty()) {
            feed_->SetStatus("type a file path", true);
            return;
        }
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec)) {
            feed_->SetStatus(path.string() + " is a directory", true);
            return;
        }
        // Armed only while the question is still on screen: an earlier
        // export landing replaces the line, and the next Enter asks again.
        const std::string overwrite = path.string() + " exists -- enter again to overwrite it";
        if (std::filesystem::exists(path, ec) &&
            (form.armed_overwrite != path.string() || feed_->status() != overwrite)) {
            form.armed_overwrite = path.string();
            feed_->SetStatus(overwrite, true);
            return;
        }
        form.armed_overwrite.clear();

        ExportOptions options;
        options.thinking = form.thinking;
        options.tools = !form.tool_calls  ? ToolCalls::kNone
                        : form.brief_tools ? ToolCalls::kBrief
                                           : ToolCalls::kFull;
        options.compaction = form.starts.empty() ? std::nullopt : form.starts[form.start].compaction;
        options.plain_text = IsPlainText(path);
        options.session_id = form.session_id;
        feed_->SetStatus("exporting...", false);
        feed_->Export(path, std::move(options));
    }

    std::shared_ptr<ExportFeed> feed_;
    std::shared_ptr<ExportForm> form_;
    std::shared_ptr<std::atomic<bool>> stale_;
    plugins::HostUi* ui_;
    const plugins::WidgetKit* widgets_;
    const client::Theme* theme_;
    std::filesystem::path start_dir_;
    std::shared_ptr<const Transcript> built_;
    ftxui::Component body_;
    ftxui::Component radio_;
    ftxui::Components focus_order_;  // path, checkboxes, start list
};

}  // namespace

std::filesystem::path ResolvePath(const std::string& typed, const std::filesystem::path& start_dir) {
    const auto first = typed.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    std::string text = typed.substr(first, typed.find_last_not_of(" \t") - first + 1);
    if (text == "~" || text.starts_with("~/")) {
        // HOME unset (a service, sudo -i): the account's own home, as a
        // shell's tilde expansion falls back to.
        const char* home = std::getenv("HOME");
        if (home == nullptr || *home == '\0') {
            const passwd* account = getpwuid(getuid());
            home = account != nullptr ? account->pw_dir : nullptr;
        }
        if (home != nullptr && *home != '\0') text = std::string(home) + text.substr(1);
    }
    std::filesystem::path path(text);
    if (path.is_relative()) path = start_dir / path;
    return path.lexically_normal();
}

ExportFeed::ExportFeed(plugins::ClientApi* api, plugins::HostUi* ui)
    : api_(api), worker_("session-export", [ui] {
          if (ui != nullptr) ui->RequestRedraw();
      }) {}

void ExportFeed::Load(const std::string& session_id) {
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        transcript_.reset();
        status_ = "reading the transcript...";
        status_error_ = false;
        exported_ = false;
        id = ++load_id_;
        if (session_id.empty()) {
            status_ = "this tab has no session to export yet";
            status_error_ = true;
            return;
        }
    }
    worker_.Post([this, session_id, id] {
        auto transcript = FetchTranscript(*api_, session_id);
        std::lock_guard<std::mutex> lock(mu_);
        if (id != load_id_) return;  // reopened meanwhile: that load owns the view
        if (transcript && transcript->pruned) {
            status_ = "this session is a run record: its transcript was purged";
            status_error_ = true;
        } else if (transcript) {
            transcript_ = std::make_shared<const Transcript>(std::move(*transcript));
            status_.clear();
            status_error_ = false;
        } else {
            status_ = "could not read the transcript (the server did not answer) -- "
                      "reopen /export to retry";
            status_error_ = true;
        }
    });
}

void ExportFeed::Export(std::filesystem::path path, ExportOptions options) {
    std::shared_ptr<const Transcript> transcript;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        transcript = transcript_;
        id = load_id_;
        if (!transcript) {
            // Nothing to write: never left on the caller's "exporting...".
            status_ = "the transcript has not loaded yet";
            status_error_ = true;
        }
    }
    if (!transcript) return;
    worker_.Post([this, path = std::move(path), options = std::move(options),
                  transcript = std::move(transcript), id] {
        // A throw (a render over a malformed row, an allocation) is a failed
        // export, not a modal left on "exporting..." for good.
        Rendered rendered;
        common::WriteOutcome outcome;
        try {
            rendered = Render(*transcript, options);
            outcome = common::write_file(path, rendered.document);
        } catch (const std::exception& error) {
            outcome.error = error.what();
        } catch (...) {
            outcome.error = "unexpected error";
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (id != load_id_) return;  // reopened meanwhile: that open owns the status line
        // The last export's outcome, whichever finished first: a failure
        // after a success stays up to fix the path and retry.
        exported_ = outcome.ok;
        if (outcome.ok) {
            status_ = "exported " + std::to_string(rendered.messages) + " messages to " +
                      path.string();
        } else {
            status_ = "export failed: " + outcome.error;
        }
        status_error_ = !outcome.ok;
    });
}

void ExportFeed::SetStatus(std::string status, bool error) {
    std::lock_guard<std::mutex> lock(mu_);
    status_ = std::move(status);
    status_error_ = error;
}

std::shared_ptr<const Transcript> ExportFeed::transcript() const {
    std::lock_guard<std::mutex> lock(mu_);
    return transcript_;
}

std::string ExportFeed::status() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

bool ExportFeed::status_is_error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_error_;
}

bool ExportFeed::exported() const {
    std::lock_guard<std::mutex> lock(mu_);
    return exported_;
}

ExportView::ExportView(plugins::ClientApi* api, plugins::FocusProvider* focus, plugins::HostUi* ui,
                       const plugins::WidgetKit* widgets, std::filesystem::path start_dir)
    : feed_(std::make_shared<ExportFeed>(api, ui)),
      focus_(focus),
      ui_(ui),
      widgets_(widgets),
      start_dir_(std::move(start_dir)) {}

const plugins::ViewSpec& ExportView::spec() const {
    static const plugins::ViewSpec kSpec{kExportViewId, "export session",
                                         plugins::ViewPlacement::Modal};
    return kSpec;
}

ftxui::Component ExportView::component() {
    return ftxui::Make<ExportComponent>(feed_, form_, stale_, ui_, widgets_, &theme_,
                                        start_dir_);
}

void ExportView::OnShow() const {
    auto& form = *form_;
    form = ExportForm{};
    form.session_id = focus_->FocusedSessionId();
    stale_->store(true);
    if (!form.session_id.empty()) {
        form.path = DefaultPath(start_dir_, form.session_id, NowUnixMs()).string();
        // At the end: an edit to the default name starts there.
        form.path_cursor = static_cast<int>(form.path.size());
    }
    feed_->Load(form.session_id);
}

bool ExportCommand::Run(const std::vector<std::string>&, const std::string&) {
    ui_->ShowView(kExportViewId);
    return true;
}

}  // namespace minimal::session_export
