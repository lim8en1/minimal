#include "list_view.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/terminal.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "modal_chrome.hpp"
#include "policy.hpp"

namespace minimal::client::ui_kit {
namespace {

using ftxui::Element;
using ftxui::Elements;
using ftxui::Event;

// Typed text: printable characters, never a control byte (an unbound
// ctrl+letter arrives as one) nor an ESC-prefixed chord.
bool IsTyped(const Event& event) {
    if (!event.is_character()) return false;
    const std::string& typed = event.character();
    return !typed.empty() && std::none_of(typed.begin(), typed.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f;   // NOLINT(readability-magic-numbers): C0 controls, DEL
    });
}

// A box no point is in. ftxui::Box{} is the cell (0,0), not empty: a box
// not drawn this frame (the header of a one-row panel) answered a click on
// the terminal's top-left cell as a click on control 0.
// max < min is FTXUI's empty box: a fact, not a policy.
constexpr ftxui::Box kNoBox{0, -1, 0, -1};  // NOLINT(readability-magic-numbers)

// One control of the header: a toggle chip, or a drop-down.
struct Control {
    enum class Kind { Toggle, Choice };
    Kind kind = Kind::Toggle;
    const ListFilter* filter = nullptr;
    const ListToggle* toggle = nullptr;   // Toggle only
};

// EscapeAware: a modal's host takes Escape to close it unless its root says
// it wants the key -- the finder does while it has text to clear, a control
// focused or a drop-down open.
class ListComponent final : public ftxui::ComponentBase, public EscapeAware {
public:
    enum class Mode { Embedded, Finder };

    ListComponent(std::shared_ptr<ListModel> model, plugins::ListViewSpec spec,
                  plugins::ListViewCallbacks callbacks, const Theme& theme, Mode mode)
        : model_(std::move(model)), spec_(std::move(spec)), callbacks_(std::move(callbacks)),
          theme_(&theme), mode_(mode) {
        for (const auto& filter : model_->Filters()) {
            if (filter.kind == ListFilterKind::Toggles) {
                for (const auto& toggle : filter.toggles) {
                    controls_.push_back({Control::Kind::Toggle, &filter, &toggle});
                }
            } else if (filter.kind == ListFilterKind::Choice && !filter.choices.empty()) {
                controls_.push_back({Control::Kind::Choice, &filter, nullptr});
            }
        }
        // Without a key resolver, every list action answers on its declared
        // default (a filter's own keys need the view's declarations).
        if (spec_.keys == nullptr) {
            for (const auto& action : ListActions()) {
                defaults_[action.id] = ParseKeySpec(action.default_key);
            }
        }
    }

    Element OnRender() override {
        model_->Pump();
        return mode_ == Mode::Finder ? RenderFinder() : RenderEmbedded();
    }

    bool OnEvent(Event event) override {
        const bool landed = model_->Pump();
        if (event.is_mouse()) return OnMouse(event, landed);
        if (open_choice_ >= 0) return OnDropDownKey(event);
        if (mode_ == Mode::Finder && OnFinderTextKey(event)) return true;
        if (OnFilterActionKey(event)) return true;
        if (!controls_.empty() && Is(kListNextControl, event)) {
            // The rows (or the finder's text) are the stop before the first.
            focus_ = focus_ + 1 >= static_cast<int>(controls_.size()) ? -1 : focus_ + 1;
            return true;
        }
        if (focus_ >= 0) return OnControlKey(event);
        return OnRowKey(event);
    }

    bool Focusable() const override { return true; }

    bool WantsEscape() const override {
        return open_choice_ >= 0 || focus_ >= 0 ||
               (mode_ == Mode::Finder && !model_->Filter().text.empty());
    }

private:
    bool Is(std::string_view action, const Event& event) const {
        if (spec_.keys != nullptr) return spec_.keys->Matches(action, event);
        const auto it = defaults_.find(std::string(action));
        return it != defaults_.end() &&
               std::find(it->second.begin(), it->second.end(), event) != it->second.end();
    }

    // --- keys ---

    bool OnFinderTextKey(const Event& event) {
        if (focus_ >= 0 && event == Event::Escape) {
            focus_ = -1;   // from a control back to the text
            return true;
        }
        if (event == Event::Escape) {
            // Escape clears typed text first, and closes on the next press
            // (the filterable menu's rule): a stray one keeps the search.
            if (!model_->Filter().text.empty()) {
                model_->SetText("");
            } else if (callbacks_.on_close) {
                callbacks_.on_close();
            }
            return true;
        }
        if (focus_ >= 0) {
            // A control's own keys, and a filter's, stay theirs; any other
            // typing goes back to the text, with the key.
            if (!IsTyped(event) || Is(kListToggleControl, event) || Is(kListSelect, event) ||
                IsFilterAction(event)) {
                return false;
            }
            focus_ = -1;
        }
        if (event == Event::Backspace) {
            const std::string& text = model_->Filter().text;
            if (!text.empty()) model_->SetText(std::string(Utf8PopGrapheme(text)));
            return true;
        }
        if (event == Event::Character(std::string(1, '\x15'))) {   // ctrl+u: kill the line
            model_->SetText("");
            return true;
        }
        if (IsTyped(event)) {
            model_->SetText(model_->Filter().text + event.character());
            return true;
        }
        return false;
    }

    const std::string& ActionOf(const Control& control) const {
        return control.kind == Control::Kind::Toggle ? control.toggle->action
                                                     : control.filter->action;
    }

    bool IsFilterAction(const Event& event) const {
        return std::any_of(controls_.begin(), controls_.end(), [&](const Control& control) {
            return !ActionOf(control).empty() && Is(ActionOf(control), event);
        });
    }

    // A toggle's or a drop-down's own key, wherever the focus is (in the
    // finder, a printable one only while the text does not have it).
    bool OnFilterActionKey(const Event& event) {
        for (const auto& control : controls_) {
            if (control.kind == Control::Kind::Toggle) {
                if (!control.toggle->action.empty() && Is(control.toggle->action, event)) {
                    model_->FlipToggle(control.toggle->id);
                    return true;
                }
            } else if (!control.filter->action.empty() && Is(control.filter->action, event)) {
                model_->StepChoice(control.filter->id, 1);
                return true;
            }
        }
        return false;
    }

    bool OnControlKey(const Event& event) {
        if (Is(kListToggleControl, event) || Is(kListSelect, event)) {
            Activate(focus_);
            return true;
        }
        if (Is(kListFold, event)) {
            focus_ = std::max(0, focus_ - 1);
            return true;
        }
        if (Is(kListUnfold, event)) {
            focus_ = std::min(static_cast<int>(controls_.size()) - 1, focus_ + 1);
            return true;
        }
        if (Is(kListUp, event) || Is(kListDown, event) || event == Event::Escape) {
            focus_ = -1;   // back to the rows (the finder: to its text)
            return true;
        }
        // A printable key: back to the rows, and theirs if a row action is
        // bound to it (`/` opens the finder, a page key pages); otherwise
        // declined, so the host hands it (and the keyboard) to the prompt.
        if (IsTyped(event)) {
            focus_ = -1;
            return OnRowKey(event);
        }
        return false;
    }

    bool OnDropDownKey(const Event& event) {
        const Control& control = controls_[static_cast<std::size_t>(open_choice_)];
        const int count = static_cast<int>(control.filter->choices.size());
        if (Is(kListUp, event)) {
            choice_cursor_ = std::clamp(choice_cursor_ - 1, 0, std::max(0, count - 1));
            return true;
        }
        if (Is(kListDown, event)) {
            choice_cursor_ = std::clamp(choice_cursor_ + 1, 0, std::max(0, count - 1));
            return true;
        }
        if (Is(kListSelect, event) || Is(kListToggleControl, event)) {
            Pick(choice_cursor_);
            return true;
        }
        if (event == Event::Escape || Is(kListFold, event)) {
            open_choice_ = -1;
            return true;
        }
        // Anything else closes it and goes on as if it had not been open.
        open_choice_ = -1;
        return OnEvent(event);
    }

    bool OnRowKey(const Event& event) {
        if (Is(kListUp, event)) {
            model_->Move(-1);
        } else if (Is(kListDown, event)) {
            model_->Move(1);
        } else if (Is(kListPageUp, event)) {
            model_->Page(-1);
        } else if (Is(kListPageDown, event)) {
            model_->Page(1);
        } else if (Is(kListFirst, event)) {
            model_->MoveToFirst();
        } else if (Is(kListLast, event)) {
            model_->MoveToLast();
        } else if (Is(kListFold, event)) {
            model_->Fold();
        } else if (Is(kListUnfold, event)) {
            model_->Unfold();
        } else if (Is(kListSelect, event)) {
            if (const ListRow* row = model_->SelectedRow(); row != nullptr && callbacks_.on_select) {
                const ListRow chosen = *row;   // the callback may refetch
                callbacks_.on_select(chosen);
            }
        } else if (mode_ == Mode::Embedded && Is(kListFind, event) && callbacks_.on_find) {
            callbacks_.on_find();
        } else {
            // Escape and the printable keys it has no use for: the host's.
            return false;
        }
        return true;
    }

    void Activate(int index) {
        const Control& control = controls_[static_cast<std::size_t>(index)];
        if (control.kind == Control::Kind::Toggle) {
            // An open drop-down closes: left open it kept the keyboard.
            open_choice_ = -1;
            model_->FlipToggle(control.toggle->id);
            return;
        }
        if (open_choice_ == index) {   // its own chip again: closes it
            open_choice_ = -1;
            return;
        }
        open_choice_ = index;
        choice_cursor_ = 0;
        const std::string current = model_->Filter().ChoiceOf(control.filter->id);
        for (std::size_t i = 0; i < control.filter->choices.size(); ++i) {
            if (control.filter->choices[i].id == current) choice_cursor_ = static_cast<int>(i);
        }
    }

    void Pick(int choice) {
        const Control& control = controls_[static_cast<std::size_t>(open_choice_)];
        if (choice >= 0 && choice < static_cast<int>(control.filter->choices.size())) {
            model_->SetChoice(control.filter->id,
                              control.filter->choices[static_cast<std::size_t>(choice)].id);
        }
        open_choice_ = -1;
    }

    // --- the mouse ---

    // `landed`: the lines changed since the last frame, whose row boxes
    // would map a click onto whatever line now sits at that index.
    bool OnMouse(Event& event, bool landed) {
        const auto& mouse = event.mouse();
        if (mouse.button == ftxui::Mouse::WheelUp || mouse.button == ftxui::Mouse::WheelDown) {
            if (!rows_box_.Contain(mouse.x, mouse.y)) return false;
            const int step = mouse.button == ftxui::Mouse::WheelUp ? -1 : 1;
            if (open_choice_ >= 0) {
                // Over an open drop-down: its own cursor, not the list's.
                const int count = static_cast<int>(
                    controls_[static_cast<std::size_t>(open_choice_)].filter->choices.size());
                choice_cursor_ = std::clamp(choice_cursor_ + step, 0, std::max(0, count - 1));
            } else {
                model_->Move(step);
            }
            return true;
        }
        if (mouse.button != ftxui::Mouse::Left || mouse.motion != ftxui::Mouse::Pressed) {
            return false;
        }
        if (open_choice_ >= 0) {
            for (std::size_t i = 0; i < choice_boxes_.size(); ++i) {
                if (choice_boxes_[i].Contain(mouse.x, mouse.y)) {
                    Pick(static_cast<int>(i));
                    return true;
                }
            }
            // A click anywhere else closes it -- on a chip, that chip acts
            // (its own: just closed); in the rows, nothing more (they are
            // under the drop-down).
            const int open = open_choice_;
            for (std::size_t i = 0; i < control_boxes_.size() && i < controls_.size(); ++i) {
                if (control_boxes_[i].Contain(mouse.x, mouse.y)) {
                    focus_ = static_cast<int>(i);
                    open_choice_ = -1;
                    if (focus_ != open) Activate(focus_);
                    return true;
                }
            }
            open_choice_ = -1;
            return rows_box_.Contain(mouse.x, mouse.y);
        }
        for (std::size_t i = 0; i < control_boxes_.size() && i < controls_.size(); ++i) {
            if (control_boxes_[i].Contain(mouse.x, mouse.y)) {
                focus_ = static_cast<int>(i);
                Activate(focus_);
                return true;
            }
        }
        if (!rows_box_.Contain(mouse.x, mouse.y)) return false;
        if (landed) return true;   // the next frame's boxes answer the next click
        for (std::size_t i = 0; i < row_boxes_.size(); ++i) {
            if (!row_boxes_[i].Contain(mouse.x, mouse.y)) continue;
            const int line_index = window_.first + static_cast<int>(i);
            if (line_index >= static_cast<int>(model_->Lines().size())) return true;
            const auto& line = model_->Lines()[static_cast<std::size_t>(line_index)];
            focus_ = -1;
            if (line.kind == ListModel::Line::Kind::Row && line.row.has_children &&
                fold_boxes_[i].Contain(mouse.x, mouse.y)) {
                model_->FlipFold(line.row.id);
                return true;
            }
            if (line_index == model_->Selected()) {
                // A click on the cursor's row chooses it, as Enter does.
                if (const ListRow* row = model_->SelectedRow(); row != nullptr &&
                                                                callbacks_.on_select) {
                    const ListRow chosen = *row;
                    callbacks_.on_select(chosen);
                }
                return true;
            }
            model_->SelectLine(line_index);
            return true;
        }
        return true;
    }

    // --- drawing ---

    const Theme& theme() const { return *theme_; }

    // The header in a narrow column: "✓you ✓run ·fail ✓done any▾" -- the
    // tick, not the color, says which toggles are on.
    Element CompactHeader() {
        Elements parts;
        control_boxes_.resize(controls_.size());
        const ListFilterState& filter = model_->Filter();
        for (std::size_t i = 0; i < controls_.size(); ++i) {
            const Control& control = controls_[i];
            Element chip;
            if (control.kind == Control::Kind::Toggle) {
                const bool on = filter.IsOn(control.toggle->id);
                const std::string& label = control.toggle->short_label.empty()
                                               ? control.toggle->label
                                               : control.toggle->short_label;
                chip = ftxui::text(std::string(on ? "✓" : "·") + label);
                if (!on) chip = std::move(chip) | Muted(theme());
            } else {
                // The current choice (the first, should the state name none
                // of them), cut to what the column leaves beside the chips.
                const auto& choices = control.filter->choices;
                std::string label = choices.empty() ? std::string() : choices.front().label;
                for (const auto& choice : choices) {
                    if (choice.id == filter.ChoiceOf(control.filter->id)) label = choice.label;
                }
                if (Utf8ColumnWidth(label) > kCompactChoiceColumns) {
                    label = TruncateUtf8Columns(label, kCompactChoiceColumns);
                }
                chip = ftxui::text(label + "▾");
            }
            if (static_cast<int>(i) == focus_) chip = std::move(chip) | SelectionStyle(theme());
            parts.push_back(ftxui::text(" "));
            parts.push_back(std::move(chip) | ftxui::reflect(control_boxes_[i]));
        }
        if (!filter.text.empty()) {
            parts.push_back(ftxui::text(" /" + filter.text) |
                            ftxui::color(theme().ColorFor("syntax_function")));
        }
        parts.push_back(ftxui::filler());
        return ftxui::hbox(std::move(parts));
    }

    Element Header() {
        if (mode_ == Mode::Embedded && spec_.compact_header) return CompactHeader();
        Elements parts;
        control_boxes_.resize(controls_.size());
        if (mode_ == Mode::Embedded && !spec_.title.empty()) {
            parts.push_back(ftxui::text(" " + spec_.title) | ftxui::color(theme().ColorFor("syntax_function")));
        }
        const ListFilterState& filter = model_->Filter();
        const ListFilter* last = nullptr;
        for (std::size_t i = 0; i < controls_.size(); ++i) {
            const Control& control = controls_[i];
            Element chip;
            if (control.kind == Control::Kind::Toggle) {
                const bool on = filter.IsOn(control.toggle->id);
                // The group's label once, before its first chip (or a gap).
                if (control.filter != last) {
                    parts.push_back(control.filter->label.empty()
                                        ? ftxui::text(" ")
                                        : ftxui::text("  " + control.filter->label + ":") |
                                              Muted(theme()));
                }
                chip = ftxui::text(std::string(on ? "[x] " : "[ ] ") + control.toggle->label);
                if (!on) chip = std::move(chip) | Muted(theme());
            } else {
                std::string label;
                for (const auto& choice : control.filter->choices) {
                    if (choice.id == filter.ChoiceOf(control.filter->id)) label = choice.label;
                }
                parts.push_back(ftxui::text("  " + control.filter->label + ":") | Muted(theme()));
                chip = ftxui::text(label + " ▾");
            }
            last = control.filter;
            if (static_cast<int>(i) == focus_) chip = std::move(chip) | SelectionStyle(theme());
            parts.push_back(ftxui::text(" "));
            parts.push_back(std::move(chip) | ftxui::reflect(control_boxes_[i]));
        }
        // The embedded list has no text field: the finder's text, when one
        // is set, is said here, so a shorter list reads as filtered.
        if (mode_ == Mode::Embedded && !filter.text.empty()) {
            parts.push_back(ftxui::text("  / " + filter.text) | ftxui::color(theme().ColorFor("syntax_function")));
        }
        parts.push_back(ftxui::filler());
        return ftxui::hbox(std::move(parts));
    }

    // The drop-down's choices, drawn over the rows while it is open.
    Elements DropDown() {
        Elements out;
        const Control& control = controls_[static_cast<std::size_t>(open_choice_)];
        choice_boxes_.assign(control.filter->choices.size(), kNoBox);
        for (std::size_t i = 0; i < control.filter->choices.size(); ++i) {
            const bool at = static_cast<int>(i) == choice_cursor_;
            Element line = ftxui::text(std::string(at ? " ❯ " : "   ") +
                                       control.filter->choices[i].label);
            if (at) line = std::move(line) | SelectionStyle(theme());
            out.push_back(std::move(line) | ftxui::reflect(choice_boxes_[i]));
        }
        return out;
    }

    Element DrawLine(const ListModel::Line& line, bool selected, bool tree, std::size_t slot) {
        using Kind = ListModel::Line::Kind;
        const std::string indent(
            static_cast<std::size_t>(line.depth * kListIndentColumns), ' ');
        if (line.kind != Kind::Row) {
            Element note;
            if (line.kind == Kind::More) {
                note = ftxui::text("    " + indent + "… more") | Muted(theme());
            } else if (line.kind == Kind::Loading) {
                note = ftxui::text("    " + indent + "loading…") | Muted(theme());
            } else {
                note = ftxui::text("    " + indent + "could not load: " + line.error) |
                       ftxui::color(theme().ColorFor("error"));
            }
            return note;
        }
        Element glyph = ftxui::text(!tree                ? ""
                                    : !line.row.has_children ? "  "
                                    : line.unfolded          ? "▾ "
                                                             : "▸ ");
        glyph = std::move(glyph) | ftxui::reflect(fold_boxes_[slot]);
        Element content;
        try {
            content = spec_.render_row
                          ? spec_.render_row(line.row, {line.depth, line.row.has_children,
                                                        line.unfolded, selected})
                          : ftxui::text(line.row.id);
        } catch (const std::exception& error) {
            content = ftxui::text(std::string("(this row failed to draw: ") + error.what() + ")") |
                      ftxui::color(theme().ColorFor("error"));
        } catch (...) {
            content = ftxui::text("(this row failed to draw)") | ftxui::color(theme().ColorFor("error"));
        }
        if (content == nullptr) content = ftxui::text("");
        // "❯ " -- the cursor glyph every list in the app marks its row with.
        Element row = ftxui::hbox({ftxui::text(selected ? "❯ " : "  "), ftxui::text(indent),
                                   std::move(glyph), std::move(content) | ftxui::flex});
        // `focus`: should the host still scroll the list (a panel shorter
        // than its header and one row), it keeps the cursor's row in view.
        if (selected) row = std::move(row) | SelectionStyle(theme()) | ftxui::focus;
        if (!line.row.selectable) row = std::move(row) | Muted(theme());
        return row;
    }

    // The rows in view, or what stands for them: virtualized -- only the
    // window's lines are drawn, whatever the list holds.
    Element Rows(int height) {
        if (open_choice_ >= 0) {
            row_boxes_.clear();
            return ftxui::vbox(DropDown()) | ftxui::reflect(rows_box_);
        }
        choice_boxes_.clear();
        window_ = model_->Viewport(height);
        const auto& lines = model_->Lines();
        Elements out;
        if (lines.empty()) {
            row_boxes_.clear();
            Element note;
            if (!model_->Error().empty()) {
                note = ftxui::paragraph(" could not load: " + model_->Error()) |
                       ftxui::color(theme().ColorFor("error"));
            } else if (!model_->Loaded() || model_->Loading()) {
                note = ftxui::text(" loading…") | Muted(theme());
            } else {
                note = ftxui::text(" " + spec_.empty_message) | Muted(theme());
            }
            return note | ftxui::reflect(rows_box_);
        }
        bool tree = false;
        for (int i = window_.first; i < window_.first + window_.count; ++i) {
            const auto& line = lines[static_cast<std::size_t>(i)];
            tree = tree || line.depth > 0 || line.row.has_children;
        }
        row_boxes_.assign(static_cast<std::size_t>(window_.count), kNoBox);
        fold_boxes_.assign(static_cast<std::size_t>(window_.count), kNoBox);
        for (int i = 0; i < window_.count; ++i) {
            const int index = window_.first + i;
            const auto slot = static_cast<std::size_t>(i);
            out.push_back(DrawLine(lines[static_cast<std::size_t>(index)], index == model_->Selected(),
                               tree, slot) |
                          ftxui::reflect(row_boxes_[slot]));
        }
        return ftxui::vbox(std::move(out)) | ftxui::reflect(rows_box_);
    }

    // The view's status line: its code, so a throw draws nothing there
    // rather than losing the list.
    std::string StatusLine() const {
        if (!spec_.status_line) return {};
        try {
            return spec_.status_line();
        } catch (...) {
            return {};
        }
    }

    Element RenderEmbedded() {
        const std::string status = StatusLine();
        const int panel = spec_.ui != nullptr ? spec_.ui->PanelRows() : 0;
        // A panel of one row: the rows alone (the cursor's line), no header
        // -- nor its last boxes, which a click would still find.
        if (panel == 1) {
            control_boxes_.assign(controls_.size(), kNoBox);
            return Rows(1);
        }
        // The header takes one of the panel's rows, the status line another
        // -- when one is left over for it: in a two-row panel the header and
        // a row are all that fit, and the status drew a third.
        const bool show_status = !status.empty() && (panel <= 0 || panel > 2);
        const int height = panel > 0 ? panel - 1 - (show_status ? 1 : 0) : kListDefaultRows;
        Elements parts{Header(), Rows(std::max(1, height))};
        if (show_status) parts.push_back(ftxui::text(" " + status) | Muted(theme()));
        return ftxui::vbox(std::move(parts));
    }

    std::string FinderHints() const {
        // The key an action is bound to: keybindings.json's, or without a
        // resolver the list's default; "" when it is unbound (no hint).
        const auto key = [this](std::string_view action) {
            if (spec_.keys != nullptr) return spec_.keys->KeyFor(action);
            for (const auto& declared : ListActions()) {
                if (declared.id == action) return declared.default_key;
            }
            return std::string();
        };
        std::string hints = "type to filter";
        if (const std::string select = key(kListSelect); !select.empty()) {
            hints += "  ·  " + select + ": choose";
        }
        const std::string next = key(kListNextControl);
        const std::string flip = key(kListToggleControl);
        if (!controls_.empty() && !next.empty()) {
            hints += "  ·  " + next + ": filters" + (flip.empty() ? "" : ", " + flip + ": flip");
        }
        for (const auto& control : controls_) {
            if (ActionOf(control).empty() || spec_.keys == nullptr) continue;
            const std::string bound = spec_.keys->KeyFor(ActionOf(control));
            if (bound.empty()) continue;
            hints += "  ·  " + bound + ": " +
                     (control.kind == Control::Kind::Toggle ? control.toggle->label
                                                            : control.filter->label);
        }
        if (open_choice_ >= 0 || focus_ >= 0) {
            hints += "  ·  esc: back";
        } else {
            hints += model_->Filter().text.empty() ? "  ·  esc: close" : "  ·  esc: clear filter";
        }
        return hints;
    }

    // The rows `text` takes wrapped at `width` columns (paragraph's word
    // wrap: a word longer than a row takes rows of its own).
    static int WrappedRows(const std::string& text, int width) {
        width = std::max(1, width);
        int rows = 1;
        int used = 0;
        std::size_t at = 0;
        while (at < text.size()) {
            const std::size_t end = std::min(text.find(' ', at), text.size());
            const int word = static_cast<int>(Utf8ColumnWidth(std::string_view(text).substr(at, end - at)));
            if (word > 0) {
                const int needed = used == 0 ? word : used + 1 + word;
                if (needed > width && used > 0) {
                    ++rows;
                    used = word;
                } else {
                    used = needed;
                }
                while (used > width) {   // a word wider than a row
                    ++rows;
                    used -= width;
                }
            }
            at = end + 1;
        }
        return rows;
    }

    Element RenderFinder() {
        const int inner = ModalInnerHeight(kMenuMaxHeight);
        const std::string hints = FinderHints();
        // The window's inside: its width less the border and a column of
        // padding each side -- what the hint paragraph wraps at.
        const int width = std::min(ftxui::Terminal::Size().dimx, kModalMaxWidth) - kListFinderSideColumns;
        const int hint_rows = WrappedRows(hints, width);
        Elements body;
        const std::string& text = model_->Filter().text;
        Elements top;
        if (text.empty()) {
            top.push_back(ftxui::text(" / type to filter") | Muted(theme()));
        } else {
            top.push_back(ftxui::text(" / " + text));
        }
        if (focus_ < 0 && open_choice_ < 0) top.push_back(ftxui::text("▏") | Muted(theme()));
        top.push_back(ftxui::filler());
        if (const std::string status = StatusLine(); !status.empty()) {
            top.push_back(ftxui::text(status + " ") | Muted(theme()));
        }
        body.push_back(ftxui::hbox(std::move(top)));
        // The fixed rows, the hint line counted as many rows as it wraps to.
        int chrome = kListFinderChromeRows - 1 + hint_rows;
        if (!controls_.empty()) {
            body.push_back(Header());
        } else {
            --chrome;
        }
        body.push_back(ModalRule(theme()));
        body.push_back(Rows(std::max(1, inner - chrome)) | ftxui::flex);
        body.push_back(ModalRule(theme()));
        body.push_back(ftxui::hbox({ftxui::text(" "), ftxui::paragraph(hints) | ftxui::flex,
                                    ftxui::text(" ")}) |
                       Muted(theme()));
        return ftxui::window(ftxui::text(" " + spec_.title + " ") | ftxui::bold,
                             ftxui::vbox(std::move(body)) |
                                 ftxui::color(theme().ColorFor("assistant_message")) |
                                 ftxui::size(ftxui::HEIGHT, ftxui::LESS_THAN, inner)) |
               ftxui::size(ftxui::WIDTH, ftxui::LESS_THAN, kModalMaxWidth) |
               ftxui::color(theme().ColorFor("border_focused"));
    }

    std::shared_ptr<ListModel> model_;
    plugins::ListViewSpec spec_;
    plugins::ListViewCallbacks callbacks_;
    const Theme* theme_;   // read per render: /theme swaps it in place
    Mode mode_;
    std::vector<Control> controls_;
    std::map<std::string, std::vector<Event>> defaults_;
    int focus_ = -1;          // a control's index; -1 = the rows (the finder: its text)
    int open_choice_ = -1;    // the control whose drop-down is open
    int choice_cursor_ = 0;
    ListModel::Window window_;
    // Where the last frame drew things, for the mouse.
    ftxui::Box rows_box_ = kNoBox;
    std::vector<ftxui::Box> row_boxes_;
    std::vector<ftxui::Box> fold_boxes_;
    std::vector<ftxui::Box> control_boxes_;
    std::vector<ftxui::Box> choice_boxes_;
};

}  // namespace

ftxui::Component MakeListView(std::shared_ptr<ListModel> model, plugins::ListViewSpec spec,
                              plugins::ListViewCallbacks callbacks, const Theme& theme) {
    return ftxui::Make<ListComponent>(std::move(model), std::move(spec), std::move(callbacks),
                                      theme, ListComponent::Mode::Embedded);
}

ftxui::Component MakeListFinder(std::shared_ptr<ListModel> model, plugins::ListViewSpec spec,
                                plugins::ListViewCallbacks callbacks, const Theme& theme) {
    return ftxui::Make<ListComponent>(std::move(model), std::move(spec), std::move(callbacks),
                                      theme, ListComponent::Mode::Finder);
}

}  // namespace minimal::client::ui_kit
