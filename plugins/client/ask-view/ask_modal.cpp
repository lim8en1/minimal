#include "ask_modal.hpp"
#include "minimal/v1/session_service.pb.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <ftxui/component/event.hpp>
#include <ftxui/dom/node.hpp>

#include "answer_field.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"
#include "policy.hpp"

namespace minimal::ask_view {

namespace plugins = minimal::client::plugins;
using minimal::client::Theme;

namespace {

std::string StringField(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return {};
    if (!it->is_string()) throw std::invalid_argument(std::string("ask: \"") + key + "\" not a string");
    return it->get<std::string>();
}

bool BoolField(const nlohmann::json& object, const char* key, bool fallback) {
    const auto it = object.find(key);
    if (it == object.end()) return fallback;
    if (!it->is_boolean()) throw std::invalid_argument(std::string("ask: \"") + key + "\" not a boolean");
    return it->get<bool>();
}

// Ephemeral per-question UI state, owned by the component (shared_ptr,
// captured by every closure): the modal is rebuilt only when the request id
// changes, so the state must outlive the factory call that built the widgets
// pointing into it.
struct QuestionState {
    // Entry strings, "1. label" -- numbered for the digit keys. Stored here
    // (not built per frame) because ftxui's ConstStringRef/ConstStringListRef
    // borrow the storage.
    std::vector<std::string> entries;
    // multiple: one stable bool per entry (deque: the checkboxes need stable
    // bool*, which vector<bool> cannot give).
    std::deque<bool> boxes;
    // single: the radiobox's selected index; meaningful only once touched
    // (FTXUI clamps -1 to 0 at first render, with no user interaction).
    int radio = -1;
    bool radio_touched = false;
    // "Type your own answer" is the TRAILING entry of `entries`/`boxes` (or
    // `radio == options.size()`) when allow_other is set, so exclusivity with
    // the real picks is structural for a radio list and cross-cleared by
    // index for a checkbox list.
    std::string other_text;
    // The text line's caret (a byte offset, bound into its Input) and the
    // top row of its drawn window (AnswerField), kept between frames.
    int other_cursor = 0;
    std::size_t other_first_row = 0;
    // Focus targets. Weak: the components' own closures hold this state, so
    // strong references here would be a cycle.
    std::weak_ptr<ftxui::ComponentBase> list;
    std::weak_ptr<ftxui::ComponentBase> input;
};

struct ModalState {
    std::vector<AskQuestion> questions;
    std::vector<QuestionState> qs;
    std::string asker;
    plugins::PromptOrigin origin;
    // Two-phase submit: false is editing (widgets live), true is the frozen
    // review list.
    bool reviewing = false;
    // A first Escape with answers entered only arms the dismissal.
    bool dismiss_armed = false;
    bool interacted = false;
    // Outside the free-text lines, stray text (the user still typing a
    // message when the question popped up) means the keys are not meant for
    // this modal: neither the rest of the sentence, its digits nor its Enter
    // picks, advances or submits until a navigation key (nobody types one
    // into a sentence) or a click resumes answering.
    bool typing = false;
    // A reply went out during the key being handled (see `reply`).
    bool replied = false;
    // Inside a bracketed paste: between the terminal's start and end
    // markers, every event is pasted text, never a key.
    bool pasting = false;
    AskKeys keys;
};

// Bracketed paste (DECSET 2004, which the host turns on): the terminal wraps
// a paste in these markers, and every line break inside it arrives as a
// plain Return -- which advanced past the question and dropped the rest of a
// pasted JSON block. FTXUI 7 hands an unknown CSI over as Event::Special with
// its bytes intact, so the markers are matchable.
constexpr std::string_view kPasteStart = "\x1b[200~";
constexpr std::string_view kPasteEnd = "\x1b[201~";

bool HasOther(const AskQuestion& question) { return question.allow_other; }
int OtherIndex(const AskQuestion& question) { return static_cast<int>(question.options.size()); }

// The question whose free-text line has the keys, or -1. There they are its
// text, never an answer key.
int FocusedTextLine(const ModalState& state) {
    if (state.reviewing) return -1;
    for (std::size_t i = 0; i < state.qs.size(); ++i) {
        // Parent(): a detached component counts as Focused() to ftxui.
        if (const auto input = state.qs[i].input.lock();
            input && input->Parent() != nullptr && input->Focused()) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Whether the list that has the keys is a checkbox list.
bool FocusedListIsCheckbox(const ModalState& state) {
    for (std::size_t i = 0; i < state.qs.size(); ++i) {
        if (const auto list = state.qs[i].list.lock(); list && list->Focused()) {
            return state.questions[i].multiple;
        }
    }
    return false;
}

// Whether `text` still fits in the answer (kAnswerMaxBytes).
bool AnswerHasRoom(const QuestionState& q, std::size_t bytes) {
    return q.other_text.size() + bytes <= kAnswerMaxBytes;
}

void InsertAtCursor(QuestionState& q, std::string_view text) {
    if (!AnswerHasRoom(q, text.size())) return;
    const auto at = static_cast<std::size_t>(
        std::clamp(q.other_cursor, 0, static_cast<int>(q.other_text.size())));
    q.other_text.insert(at, text);
    q.other_cursor = static_cast<int>(at + text.size());
}

bool MatchesAny(const std::vector<ftxui::Event>& keys, const ftxui::Event& event) {
    return std::find(keys.begin(), keys.end(), event) != keys.end();
}

// Whether a typed answer says anything: one of only spaces, tabs and line
// breaks (the newline key and a paste both reach it) is no answer, and never
// reaches the model as a blank quoted one.
bool HasText(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") != std::string::npos;
}

bool OtherChosen(const AskQuestion& question, const QuestionState& qs) {
    if (!HasOther(question)) return false;
    if (question.multiple) return !qs.boxes.empty() && qs.boxes.back();
    return qs.radio_touched && qs.radio == OtherIndex(question);
}

bool SlotAnswered(const AskQuestion& question, const QuestionState& qs) {
    if (OtherChosen(question, qs)) return HasText(qs.other_text);
    if (question.multiple) {
        for (std::size_t j = 0; j < question.options.size(); ++j) {
            if (qs.boxes[j]) return true;
        }
        return false;
    }
    return qs.radio_touched && qs.radio >= 0 && qs.radio < OtherIndex(question);
}

// What Escape would discard: what submitting would send. Text typed into a
// "Type your own answer" since unticked is no answer (CollectAnswer drops it).
bool AnyAnswered(const ModalState& state) {
    for (std::size_t i = 0; i < state.questions.size(); ++i) {
        if (SlotAnswered(state.questions[i], state.qs[i])) return true;
    }
    return false;
}

nlohmann::json CollectAnswer(const ModalState& state) {
    nlohmann::json answers = nlohmann::json::array();
    for (std::size_t i = 0; i < state.questions.size(); ++i) {
        const auto& question = state.questions[i];
        const auto& qs = state.qs[i];
        nlohmann::json slot = nlohmann::json::object();
        slot["selected"] = nlohmann::json::array();
        slot["other"] = "";
        if (OtherChosen(question, qs)) {
            if (HasText(qs.other_text)) slot["other"] = qs.other_text;
        } else if (question.multiple) {
            for (std::size_t j = 0; j < question.options.size(); ++j) {
                if (qs.boxes[j]) slot["selected"].push_back(question.options[j].label);
            }
        } else if (SlotAnswered(question, qs)) {
            slot["selected"].push_back(question.options[qs.radio].label);
        }
        answers.push_back(std::move(slot));
    }
    return nlohmann::json{{"answers", std::move(answers)}};
}

// The review-screen lines for ONE question, mirroring CollectAnswer exactly --
// whatever the review shows is what submission sends. A typed answer of
// several lines shows its first kReviewAnswerMaxLines and how many follow.
std::vector<std::string> ReviewLines(const AskQuestion& question, const QuestionState& qs) {
    if (OtherChosen(question, qs)) {
        if (!HasText(qs.other_text)) return {"(not answered)"};
        const std::vector<std::string> lines = AnswerDisplayLines(qs.other_text);
        if (lines.size() == 1) return {"-> your answer: " + lines[0]};
        std::vector<std::string> out{"-> your answer:"};
        const std::size_t shown = std::min(lines.size(), kReviewAnswerMaxLines);
        for (std::size_t k = 0; k < shown; ++k) out.push_back("   " + lines[k]);
        if (lines.size() > shown) {
            out.push_back("   (+" + std::to_string(lines.size() - shown) + " more lines)");
        }
        return out;
    }
    if (question.multiple) {
        std::string joined;
        for (std::size_t j = 0; j < question.options.size(); ++j) {
            if (!qs.boxes[j]) continue;
            if (!joined.empty()) joined += ", ";
            joined += question.options[j].label;
        }
        return {joined.empty() ? "(not answered)" : "-> " + joined};
    }
    if (SlotAnswered(question, qs)) return {"-> " + question.options[qs.radio].label};
    return {"(not answered)"};
}

void Focus(const std::weak_ptr<ftxui::ComponentBase>& target) {
    if (const auto component = target.lock()) component->TakeFocus();
}

// Passes its child every event except a mouse event that is not a left press:
// FTXUI's Radiobox takes focus when a pointer merely passes over a row, which
// moved the keys (and the cursor) to whichever question the mouse rested on.
// A CatchEvent cannot do this -- a handler returning false still forwards.
class ClicksOnly final : public ftxui::ComponentBase {
public:
    explicit ClicksOnly(ftxui::Component child) { Add(std::move(child)); }

    bool OnEvent(ftxui::Event event) override {
        if (event.is_mouse() && (event.mouse().button != ftxui::Mouse::Left ||
                                 event.mouse().motion != ftxui::Mouse::Pressed)) {
            return false;
        }
        return ComponentBase::OnEvent(std::move(event));
    }
};

// Its child without the child's focus anchor: see the title anchor in
// MakeAskModal's renderer.
class UnanchoredNode final : public ftxui::Node {
public:
    explicit UnanchoredNode(ftxui::Element child) : Node({std::move(child)}) {}

    void ComputeRequirement() override {
        Node::ComputeRequirement();
        requirement_.focused = {};
    }
    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        children_[0]->SetBox(box);
    }
};

ftxui::Element Unanchored(ftxui::Element child) {
    return std::make_shared<UnanchoredNode>(std::move(child));
}

// The digit a key event names, 1-9, or 0 for none.
int DigitOf(const ftxui::Event& event) {
    if (!event.is_character()) return 0;
    const auto& c = event.character();
    if (c.size() != 1 || c[0] < '1' || c[0] > '9') return 0;
    return c[0] - '0';
}

}  // namespace

std::vector<AskQuestion> ParsePayload(const nlohmann::json& payload) {
    if (!payload.is_object()) throw std::invalid_argument("ask: payload is not an object");
    const auto it = payload.find("questions");
    if (it == payload.end() || !it->is_array() || it->empty()) {
        throw std::invalid_argument("ask: no questions");
    }
    std::vector<AskQuestion> questions;
    for (const auto& wire : *it) {
        if (!wire.is_object()) throw std::invalid_argument("ask: question is not an object");
        AskQuestion question;
        question.question = StringField(wire, "question");
        if (question.question.empty()) throw std::invalid_argument("ask: question without text");
        question.header = StringField(wire, "header");
        question.multiple = BoolField(wire, "multiple", false);
        question.allow_other = BoolField(wire, "allow_other", true);
        const auto options = wire.find("options");
        if (options == wire.end() || !options->is_array() || options->empty()) {
            throw std::invalid_argument("ask: question without options");
        }
        for (const auto& option : *options) {
            if (!option.is_object()) throw std::invalid_argument("ask: option is not an object");
            AskOption parsed{StringField(option, "label"), StringField(option, "description")};
            // The label IS the answer: blank or repeated, the reply is ambiguous.
            if (parsed.label.empty()) throw std::invalid_argument("ask: option without a label");
            for (const auto& earlier : question.options) {
                if (earlier.label == parsed.label) {
                    throw std::invalid_argument("ask: option labels repeat");
                }
            }
            question.options.push_back(std::move(parsed));
        }
        // One row per digit key (1-9) at most.
        constexpr std::size_t kDigitKeys = '9' - '0';
        if (question.options.size() + (question.allow_other ? 1 : 0) > kDigitKeys) {
            throw std::invalid_argument("ask: too many options");
        }
        questions.push_back(std::move(question));
    }
    return questions;
}

AskKeys ResolveAskKeys(const plugins::HostUi* ui) {
    AskKeys keys;
    if (ui == nullptr) return keys;
    // The prompt editor declares the action; whatever the user bound it to
    // (keybindings.json) is what the keymap lists. Unbound or absent: none.
    for (const auto& binding : ui->KeyBindings()) {
        if (binding.id != "prompt.newline") continue;
        keys.newline = minimal::client::ParseKeySpec(binding.key);
        if (!keys.newline.empty()) keys.newline_name = binding.key;
        break;
    }
    return keys;
}

ftxui::Element WrappedOptionEntry(const std::string& text_label, bool picked, bool cursor,
                                  const char* marker_on, const char* marker_off,
                                  const std::string& description,
                                  const ftxui::Decorator& selection,
                                  const ftxui::Decorator& muted) {
    using namespace ftxui;
    Element marker = text(picked ? marker_on : marker_off);
    Element label = paragraph(text_label);
    if (cursor) {
        label |= bold;
        label |= selection;
    }
    Elements column = {label};
    if (!description.empty()) column.push_back(paragraph(description) | muted);
    return hbox({marker, vbox(std::move(column)) | flex});
}

std::string OriginLine(std::string_view asker, const plugins::PromptOrigin& origin) {
    if (!origin.elsewhere) return {};
    std::string line = "⤷ from ";
    // Untrusted words (a model wrote a launch's title): no control character
    // reaches the terminal.
    line += asker.empty() ? std::string("another session")
                          : minimal::client::StripControlChars(asker);
    if (!origin.path.empty() && !origin.path.back().title.empty()) {
        line += " › \"" +
                minimal::client::TruncateUtf8Columns(
                    minimal::client::StripControlChars(origin.path.back().title),
                    kOriginTitleColumns) +
                "\"";
    }
    return line;
}

std::string OriginPlace(const plugins::PromptOrigin& origin) {
    if (!origin.elsewhere || origin.path.size() < 2) return {};
    std::string place = "in ";
    for (std::size_t i = 0; i < origin.path.size(); ++i) {
        if (i > 0) place += " › ";
        const auto& crumb = origin.path[i];
        // The unit's top reads as its tab does until it is named.
        const std::string unnamed = i == 0 ? std::string(plugins::kUnnamedSessionLabel)
                                           : crumb.session_id.substr(0, kOriginIdChars);
        place += crumb.title.empty()
                     ? unnamed
                     : minimal::client::TruncateUtf8Columns(
                           minimal::client::StripControlChars(crumb.title), kOriginCrumbColumns);
    }
    return place;
}

ftxui::Component MakeAskModal(std::vector<AskQuestion> questions, std::string asker,
                              const Theme& theme, const plugins::WidgetKit& widgets,
                              std::function<void(plugins::PromptReply)> on_reply,
                              AskKeys keys, plugins::PromptOrigin origin) {
    using namespace ftxui;

    const auto state = std::make_shared<ModalState>();
    state->keys = std::move(keys);
    state->questions = std::move(questions);
    state->qs.resize(state->questions.size());
    state->asker = std::move(asker);
    state->origin = std::move(origin);
    const int count = static_cast<int>(state->questions.size());
    const Decorator selection = minimal::client::SelectionStyle(theme);
    const Decorator muted = minimal::client::Muted(theme);

    // Sends the reply at most once per key; the event handler below clears
    // the latch as each key arrives.
    const auto reply = [state, on_reply](plugins::PromptReply answer) {
        if (state->replied) return;
        state->replied = true;
        on_reply(std::move(answer));
    };
    const auto submit = [state, reply] {
        reply({v1::PROMPT_OUTCOME_ANSWERED, CollectAnswer(*state)});
    };
    // Past the last question: review, or -- for a lone single-pick question,
    // where the review would only echo the one row just picked -- submit.
    // Not when it was skipped (Tab): that sent an empty answer at once, with
    // nothing to say it would; the review shows "(not answered)" first.
    const auto finish = [state, submit, count] {
        if (count == 1 && !state->questions[0].multiple &&
            SlotAnswered(state->questions[0], state->qs[0])) {
            submit();
        } else {
            state->reviewing = true;
        }
    };
    const auto advance = [state, finish, count](int index) {
        if (index + 1 < count) {
            Focus(state->qs[index + 1].list);
        } else {
            finish();
        }
    };
    // Tab: the next question, and past the last always the review list --
    // even for a lone question already picked, whose pick only Enter (or a
    // digit) sends at once.
    const auto skip = [state, count](int index) {
        if (index + 1 < count) {
            Focus(state->qs[index + 1].list);
        } else {
            state->reviewing = true;
        }
    };

    Components question_components;
    for (int i = 0; i < count; ++i) {
        const auto& question = state->questions[i];
        auto& qs = state->qs[i];
        const bool other_allowed = HasOther(question);
        const int other_index = OtherIndex(question);

        for (std::size_t j = 0; j < question.options.size(); ++j) {
            qs.entries.push_back(std::to_string(j + 1) + ". " + question.options[j].label);
        }
        if (other_allowed) {
            qs.entries.push_back(std::to_string(other_index + 1) + ". Type your own answer");
        }

        // The free-text line is a sibling of the list (neither Radiobox nor
        // Checkbox can host an inline child), attached to `other_container`
        // only while "Type your own answer" is the current pick -- an
        // invisible-but-focusable input is never left in the tree.
        auto other_container = Container::Vertical({});
        InputOption input_option;
        input_option.content = &qs.other_text;
        input_option.cursor_position = &qs.other_cursor;
        input_option.multiline = true;   // its arrows walk the answer's lines
        auto raw_input = Input(std::move(input_option));
        auto keyed = CatchEvent(raw_input, [state, i, advance, skip](const Event& event) {
            // The prompt's own newline key, first: its event's bytes (alt+enter
            // is two) are not what it inserts. Mid-paste a matching byte (a
            // binding to a printable key) is text, which the Input types.
            if (!state->pasting && MatchesAny(state->keys.newline, event)) {
                if (AnswerHasRoom(state->qs[i], 1)) InsertAtCursor(state->qs[i], "\n");
                return true;
            }
            // A full answer takes no more text: typed or pasted, a character
            // past the bound is dropped here, before the Input inserts it.
            if (event.is_character() && !AnswerHasRoom(state->qs[i], event.character().size())) {
                return true;
            }
            if (event == Event::Return) {
                // An empty or blank free-text answer is not an answer: stay.
                if (HasText(state->qs[i].other_text)) advance(i);
                return true;
            }
            if (event == Event::Escape) {
                // Leave the text line, keep the answers.
                Focus(state->qs[i].list);
                return true;
            }
            // Tab skips ahead here as on the list, the text kept: left to the
            // containers, it moved the keys to whichever widget FTXUI's own
            // Tab order reached. (Mid-paste a Tab never gets here: it is
            // pasted text.)
            if (event == Event::Tab) {
                skip(i);
                return true;
            }
            return false;
        });
        // Drawn by AnswerField (wrapped, height-capped), not by the Input:
        // see answer_field.hpp. The Input never renders, so it cannot map a
        // click either -- a click on the field gives it the keys here.
        const auto field_box = std::make_shared<Box>();
        auto drawn = Renderer(keyed, [state, i, &theme, field_box] {
            auto& q = state->qs[i];
            const auto self = q.input.lock();
            return AnswerField(q.other_text, q.other_cursor, self && self->Focused(),
                               q.other_first_row, "your answer", theme) |
                   reflect(*field_box);
        });
        auto input = CatchEvent(drawn, [state, i, field_box](const Event& event) {
            if (!event.is_mouse()) return false;
            // ClicksOnly lets only a left press through.
            const auto mouse = Event(event).mouse();
            if (!field_box->Contain(mouse.x, mouse.y)) return false;
            Focus(state->qs[i].input);
            return true;
        });
        qs.input = input;
        const auto sync_other = [state, i, other_container, input] {
            other_container->DetachAllChildren();
            if (OtherChosen(state->questions[i], state->qs[i])) other_container->Add(input);
        };

        Component list;
        if (question.multiple) {
            for (std::size_t j = 0; j < qs.entries.size(); ++j) qs.boxes.push_back(false);
            // One on_change per entry, callable from the digit keys too.
            auto toggled = std::make_shared<std::vector<std::function<void()>>>();
            // Each row's own component: the cursor is the row that has focus,
            // asked of the component itself. FTXUI's EntryState conflates it
            // with Active() (the container's remembered child, true in every
            // question, focused or not) and a stale mouse hover. Weak: the
            // rows' closures would otherwise own their own components.
            auto rows = std::make_shared<std::vector<std::weak_ptr<ftxui::ComponentBase>>>();
            Components boxes;
            for (std::size_t j = 0; j < qs.entries.size(); ++j) {
                const bool is_other = other_allowed && static_cast<int>(j) == other_index;
                toggled->push_back([state, i, j, is_other, other_allowed, sync_other, rows] {
                    // A toggle by digit or click moves the cursor to its row,
                    // as space and Enter already do.
                    Focus((*rows)[j]);
                    auto& q = state->qs[i];
                    if (!other_allowed) return;
                    // "Other" and real picks are mutually exclusive: the wire
                    // contract never accepts a selection alongside free text.
                    const bool into_line = is_other && q.boxes.back();
                    if (into_line) {
                        for (std::size_t k = 0; k + 1 < q.boxes.size(); ++k) q.boxes[k] = false;
                    } else if (!is_other && q.boxes[j]) {
                        q.boxes.back() = false;
                    }
                    sync_other();
                    // Ticked, however: what comes next is the answer's text,
                    // which the list would swallow as stray typing.
                    if (into_line) Focus(q.input);
                });
                CheckboxOption option_state;
                option_state.label = ConstStringRef(qs.entries[j]);
                option_state.checked = Ref<bool>(&qs.boxes[j]);
                const std::string description =
                    is_other ? "" : question.options[j].description;
                option_state.transform = [description, selection, muted, rows,
                                          j](const EntryState& s) {
                    const auto row = (*rows)[j].lock();
                    return WrappedOptionEntry(s.label, s.state, row && row->Focused(), "▣ ",
                                              "☐ ", description, selection, muted);
                };
                option_state.on_change = (*toggled)[j];
                boxes.push_back(Checkbox(std::move(option_state)));
                rows->push_back(boxes.back());
            }
            list = CatchEvent(Container::Vertical(std::move(boxes)),
                              [state, i, toggled, rows, advance, skip](const Event& event) {
                auto& q = state->qs[i];
                if (const int digit = DigitOf(event);
                    digit > 0 && digit <= static_cast<int>(q.boxes.size())) {
                    q.boxes[digit - 1] = !q.boxes[digit - 1];
                    (*toggled)[digit - 1]();
                    return true;
                }
                // Space on the last row, toggled here: the Checkbox takes the
                // focus back after its on_change, out of the line a tick of
                // "Type your own answer" moved it into.
                if (event == Event::Character(' ') && !rows->empty()) {
                    if (const auto last = rows->back().lock(); last && last->Focused()) {
                        q.boxes.back() = !q.boxes.back();
                        toggled->back()();
                        return true;
                    }
                }
                if (event == Event::Tab) {   // skip ahead, picks as they are
                    skip(i);
                    return true;
                }
                if (event == Event::Return) {
                    if (OtherChosen(state->questions[i], q) && !HasText(q.other_text)) {
                        Focus(q.input);
                    } else {
                        advance(i);
                    }
                    return true;
                }
                return false;
            });
        } else {
            RadioboxOption radio_state;
            radio_state.entries = ConstStringListRef(&qs.entries);
            radio_state.selected = &qs.radio;
            // Not a pick: FTXUI fires on_change for every highlight move too,
            // so it only keeps the free-text line in step. A pick is touched
            // where it is made -- commit() below (keys) and the left click.
            radio_state.on_change = [sync_other] { sync_other(); };
            radio_state.transform = [state, i, other_index, selection,
                                     muted](const EntryState& s) {
                const std::string description =
                    s.index == other_index
                        ? ""
                        : state->questions[i].options[s.index].description;
                // The pick needs a touch: FTXUI clamps the selected index
                // from -1 to 0 at first render, which is not an answer.
                const bool picked = s.state && state->qs[i].radio_touched;
                // `active` is the row the keys act on, but FTXUI sets it in
                // every list, focused or not: only the focused question has
                // a cursor. (`focused` is not used: a click moves it apart
                // from `active` -- see the mouse handling below.)
                const auto list = state->qs[i].list.lock();
                const bool cursor = s.active && list && list->Focused();
                return WrappedOptionEntry(s.label, picked, cursor, "◉ ", "○ ", description,
                                          selection, muted);
            };
            auto radio = Radiobox(std::move(radio_state));
            // Commit the highlighted row. FTXUI fires on_change only when the
            // selection CHANGES, and its render-time clamp already made row 0
            // "selected" -- so picking row 0 would otherwise never register.
            // The touch is recorded here, whatever FTXUI reports.
            // Picking "Type your own answer" -- by any key or a click --
            // moves into its line: what comes next is the answer's text,
            // which the list would swallow as stray typing.
            const auto commit = [state, i, radio, sync_other, other_index] {
                radio->OnEvent(Event::Character(" "));
                state->qs[i].radio_touched = true;
                sync_other();
                if (state->qs[i].radio == other_index) Focus(state->qs[i].input);
            };
            const auto commit_and_move = [state, i, commit, advance, other_index] {
                commit();
                if (state->qs[i].radio != other_index) advance(i);
            };
            const int rows = static_cast<int>(qs.entries.size());
            list = CatchEvent(radio, [state, i, radio, rows, commit, commit_and_move, skip,
                                      sync_other, other_index](Event event) {
                if (event.is_mouse()) {   // a left press: ClicksOnly drops the rest
                    if (!radio->OnEvent(event)) return false;
                    // A left press on a row picks it -- even the row FTXUI's
                    // clamp already "selected", which fires no on_change.
                    state->qs[i].radio_touched = true;
                    // FTXUI's click moves the pick but not the row the keys
                    // act on: walk that row to the click, or the next Enter
                    // re-picks the old row. The walk's bound is fixed first:
                    // it must not depend on what the arrows do to the pick.
                    const int clicked = state->qs[i].radio;
                    for (int k = 0; k < rows; ++k) radio->OnEvent(Event::ArrowUp);
                    for (int k = 0; k < clicked; ++k) radio->OnEvent(Event::ArrowDown);
                    sync_other();
                    if (clicked == other_index) Focus(state->qs[i].input);
                    return true;
                }
                if (event == Event::Tab) {   // skip ahead without picking
                    skip(i);
                    return true;
                }
                if (event == Event::Character(" ")) {
                    commit();
                    return true;
                }
                if (event == Event::Return) {
                    commit_and_move();
                    return true;
                }
                if (const int digit = DigitOf(event); digit > 0 && digit <= rows) {
                    // Move the highlight to that row, then pick it -- through
                    // the widget's own keys, so its hover and selection agree.
                    for (int k = 0; k < rows; ++k) radio->OnEvent(Event::ArrowUp);
                    for (int k = 1; k < digit; ++k) radio->OnEvent(Event::ArrowDown);
                    commit_and_move();
                    return true;
                }
                return false;
            });
        }
        qs.list = list;

        Components block{list};
        // FTXUI draws an empty container as the text "Empty container":
        // render nothing until the free-text line is attached.
        if (other_allowed) {
            block.push_back(Renderer(other_container, [other_container] {
                return other_container->ChildCount() == 0 ? emptyElement()
                                                          : other_container->Render();
            }));
        }
        // ONE container child per question: the renderer addresses children
        // as ChildAt(question index).
        question_components.push_back(Container::Vertical(std::move(block)));
    }
    auto all = Container::Vertical(std::move(question_components));
    // A new modal starts on its first question -- never on whatever FTXUI's
    // container last defaulted to.
    if (!state->qs.empty()) Focus(state->qs[0].list);

    // The asker is untrusted words (a model wrote a launch's title): one
    // title row, so no line break of its own.
    const std::string title = state->asker.empty()
                                  ? std::string("the assistant asks")
                                  : minimal::client::StripControlChars(state->asker) + " asks";
    auto body = Renderer(Make<ClicksOnly>(all), [all, state, &theme, &widgets, title, count] {
        Elements rows;
        rows.push_back(text(title) | bold | color(theme.ColorFor("attention")));
        // Another member's question: marked in its own line and style, so it
        // is never read as the shown session's -- a badge on the tool color.
        if (const std::string line = OriginLine(state->asker, state->origin); !line.empty()) {
            rows.push_back(
                hbox({text(" " + line + " ") | bold | minimal::client::ToolBadgeStyle(theme),
                      filler()}));
            if (const std::string place = OriginPlace(state->origin); !place.empty()) {
                rows.push_back(paragraph(place) | color(theme.ColorFor("tool")));
            }
        }
        const auto name_of = [count](int i, const AskQuestion& question) {
            std::string name = count > 1 ? std::to_string(i + 1) + "/" + std::to_string(count)
                                         : std::string{};
            if (!question.header.empty()) name += (name.empty() ? "" : "  ") + question.header;
            return name;
        };
        if (state->reviewing) {
            int first_line = -1;
            for (int i = 0; i < count; ++i) {
                const auto& question = state->questions[i];
                if (i > 0) rows.push_back(widgets.ModalRule(theme));
                // Its header, or -- with none, or only "2/3" to go by -- its
                // question: the answers must map to what was asked.
                std::string name = name_of(i, question);
                if (question.header.empty()) name += (name.empty() ? "" : "  ") + question.question;
                rows.push_back(paragraph(name) | bold);
                const auto lines = ReviewLines(question, state->qs[i]);
                if (first_line < 0) first_line = static_cast<int>(rows.size());
                if (lines.size() == 1) {
                    rows.push_back(paragraph(lines[0]));
                } else {
                    // A multi-line answer as typed: paragraph() would fold
                    // a pasted block's indentation away.
                    for (const auto& line : lines) {
                        rows.push_back(minimal::client::WrappedLine(
                            {{line, Color::Default}}, minimal::client::MutedColor(theme)));
                    }
                }
            }
            if (!state->interacted && first_line >= 0) rows[first_line] |= focus;
            return widgets.ModalFrame(theme, "review answers", std::move(rows), {},
                                      state->pasting ? "pasting  ·  esc: stop pasting"
                                                     : "enter: submit  ·  esc: edit answers",
                                      client::ModalAccent::Attention);
        }
        for (int i = 0; i < count; ++i) {
            const auto& question = state->questions[i];
            if (i > 0) rows.push_back(widgets.ModalRule(theme));
            const std::string name = name_of(i, question);
            if (!name.empty()) rows.push_back(paragraph(name) | bold);
            rows.push_back(paragraph(question.question));
            // Untouched, the title anchors the viewport: FTXUI's Checkbox and
            // Radiobox tag their own rows `focus`, and the focused widget's
            // tag outranks a plain one -- the frame opened centred on the
            // first row, a tall question's title scrolled away.
            Element widget = all->ChildAt(i)->Render();
            rows.push_back(state->interacted ? std::move(widget) : Unanchored(std::move(widget)));
        }
        if (!state->interacted) rows[0] |= focus;
        // Escape stops the turn as well as closing the questions (see
        // `dismiss`), and a lone single-pick question sends on its pick:
        // the hints say both, "dismiss" and "next" alone undersold them.
        const bool sends_on_pick = count == 1 && !state->questions[0].multiple;
        const std::string newline_hint =
            state->keys.newline.empty() ? "" : "  ·  " + state->keys.newline_name + ": new line";
        const int text_line = FocusedTextLine(*state);
        // The keys of the list that has them: a single pick's Enter and digit
        // pick AND move on; a checkbox list's toggle, its Enter moves on.
        const bool on_checkboxes = FocusedListIsCheckbox(*state);
        const std::string moves_on = sends_on_pick ? "send" : "next";
        const std::string hints =
            state->pasting ? "pasting  ·  esc: stop pasting"
            : state->dismiss_armed
                ? "esc again: discard your answers & stop the turn  ·  any other key: keep editing"
            : text_line >= 0
                ? std::string(AnswerHasRoom(state->qs[text_line], 1) ? ""
                                                                     : "the answer is full  ·  ") +
                      // Blank, Enter stays put: a blank line is no answer.
                      (HasText(state->qs[text_line].other_text) ? "enter: " + moves_on
                                                                : std::string("tab: skip")) +
                      newline_hint + "  ·  esc: back to the list"
            : state->typing
                ? "typing went here, not to the question  ·  ↑/↓: answer  ·  "
                  "esc: dismiss & stop the turn"
            : on_checkboxes
                // One row at the modal's width: "esc: dismiss & stop the
                // turn" wrapped these, splitting the Escape hint in two.
                ? "space/1-9: toggle  ·  enter: next  ·  tab: skip  ·  esc: stop the turn"
                : "enter/1-9: pick & " + moves_on +
                      "  ·  space: pick  ·  tab: skip  ·  esc: stop the turn";
        const std::string window_title =
            count > 1 ? std::to_string(count) + " questions" : std::string("question");
        return widgets.ModalFrame(theme, window_title, std::move(rows), {}, hints,
                                  client::ModalAccent::Attention);
    });

    // Escape is the turn-cancel key everywhere else: closing the questions
    // with it stops the turn too, instead of letting the model carry on
    // without the answers.
    const auto dismiss = [reply] {
        reply({v1::PROMPT_OUTCOME_DISMISSED, nullptr, /*stop_turn=*/true});
    };
    // Runs BEFORE the widgets (CatchEvent's handler sees events first), so
    // Enter/Escape are offered to the focused widget explicitly and only
    // their unclaimed remainder is handled here.
    return CatchEvent(body, [state, all, submit, finish, dismiss](const Event& event) {
        if (event == Event::Custom) return false;   // the host's frame wake-up, not a key
        // A key reaching the modal after a reply: either the send was
        // refused (a stalled stream) and the server is still parked on the
        // prompt, so this key may answer again, or it went out and the host
        // has yet to tear the modal down -- the host then drops the repeat.
        state->replied = false;
        // A key or a click; a pointer merely passing over (which ClicksOnly
        // drops) is no interaction -- it handed the viewport to the widgets'
        // anchors and scrolled a tall question's title away.
        if (!event.is_mouse() || (Event(event).mouse().button == Mouse::Left &&
                                  Event(event).mouse().motion == Mouse::Pressed)) {
            state->interacted = true;
        }
        if (event.input().find(kPasteStart) != std::string::npos) {
            state->pasting = true;
            state->dismiss_armed = false;
            return true;
        }
        if (event.input().find(kPasteEnd) != std::string::npos) {
            state->pasting = false;
            return true;
        }
        // Mid-paste nothing is a key -- a pasted line break must not advance,
        // pick or submit -- but Ctrl+C still reaches the turn-cancel, and
        // Escape ends the paste: the end marker can go missing (another layer
        // hiding this one mid-paste takes it), and without a way
        // out every key would stay text. A lone Escape cannot come from a
        // paste: a pasted ESC byte arrives with what follows it.
        if (state->pasting && (event == Event::CtrlC || event == Event::Escape)) {
            state->pasting = false;
            if (event == Event::Escape) return true;
        }
        if (state->pasting && !event.is_mouse()) {
            const int line = FocusedTextLine(*state);
            if (line < 0) {
                // Text that missed its line, like typing on a list.
                if (!state->reviewing) state->typing = true;
                return true;
            }
            auto& q = state->qs[line];
            if (event == Event::Return) {
                InsertAtCursor(q, "\n");
                return true;
            }
            if (event == Event::Tab) {
                InsertAtCursor(q, "\t");
                return true;
            }
            // The Input types characters; anything else (an Escape or an
            // arrow made of pasted bytes) is not a key either.
            return !event.is_character();
        }
        if (event.is_mouse()) {
            // A click is aimed: it resumes answering.
            const auto mouse = Event(event).mouse();
            if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed) {
                state->typing = false;
                // Like any key but Escape: answering again takes back the
                // armed dismissal, whose hint otherwise stayed up.
                state->dismiss_armed = false;
            }
        } else if (event != Event::Escape && event != Event::CtrlC && FocusedTextLine(*state) < 0) {
            // Any key but Escape keeps editing, as the armed hint says --
            // stray text included, or the next Escape discarded the answers.
            state->dismiss_armed = false;
            // The review swallows text anyway; marking it typing there muted
            // the keys after Escape went back to editing.
            if (!state->reviewing && event.is_character() && DigitOf(event) == 0 &&
                event != Event::Character(" ")) {
                state->typing = true;
                return true;
            }
            if (state->typing) {
                const bool navigation = event == Event::ArrowUp || event == Event::ArrowDown ||
                                        event == Event::Tab || event == Event::TabReverse;
                if (!navigation) return true;
                state->typing = false;
            }
        }
        if (state->reviewing) {
            if (event == Event::Return) {
                submit();
                return true;
            }
            if (event == Event::Escape) {
                state->reviewing = false;
                return true;
            }
            // Frozen: swallow everything the editing widgets could mutate
            // with, but let Ctrl+C reach the host's turn-cancel.
            return event != Event::CtrlC;
        }
        if (event == Event::Escape) {
            if (all->OnEvent(event)) {   // the text line: back to its list
                state->dismiss_armed = false;
                return true;
            }
            if (AnyAnswered(*state) && !state->dismiss_armed) {
                state->dismiss_armed = true;
                return true;
            }
            dismiss();
            return true;
        }
        if (event.is_mouse()) return false;   // hover must not disarm
        state->dismiss_armed = false;
        if (event == Event::Return) {
            if (!all->OnEvent(event)) finish();
            return true;
        }
        return false;
    });
}

ftxui::Component AskPromptRenderer::Make(
    const plugins::PromptView& prompt, const Theme& theme,
    std::function<void(plugins::PromptReply)> on_reply) const {
    return MakeAskModal(ParsePayload(prompt.payload), std::string(prompt.asker), theme, *widgets_,
                        std::move(on_reply), ResolveAskKeys(ui_), prompt.origin);
}

}  // namespace minimal::ask_view
