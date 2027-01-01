#include "consent_modals.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>

#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/box.hpp>
#include <ftxui/screen/terminal.hpp>
#include "policy.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client::consent_prompts {

std::vector<std::string> GrantToggles::GrantedKeys(const PendingPermission& request) const {
    std::vector<std::string> keys;
    const std::size_t count = std::min(selected.size(), request.grants.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (selected[i]) keys.push_back(request.grants[i].key());
    }
    return keys;
}

namespace {

using ftxui::Element;
using ftxui::Elements;

// A hit box no click is inside, until a render reflects the row's real one.
// ftxui::Box{} is the cell (0,0), not nothing: a click there before the
// first frame (or on a row not drawn) answered the first row.
// max < min is FTXUI's empty box: a fact, not a policy.
constexpr ftxui::Box kNoHitBox{0, -1, 0, -1};  // NOLINT(readability-magic-numbers)

// THE LOWER-BOUND OBLIGATION: what an incomplete disclosure does not cover,
// so "allow" is never read as "exactly this command" -- the allow covers what
// actually runs. One note for the full prompt and the approvals list.
constexpr const char* kLowerBoundNote =
    "This is what the command NAMED — it may reach more. Allowing it allows what the "
    "command actually runs, not just this text.";

// A member's label: its title, else -- the unit's top (`top`) reading as
// its tab does -- the start of its id (a member named nothing yet still
// reads as a someone).
std::string CrumbLabel(const plugins::MemberCrumb& crumb, bool top) {
    if (!crumb.title.empty()) {
        return TruncateUtf8Columns(StripControlChars(crumb.title), kOriginCrumbColumns);
    }
    return top ? std::string(plugins::kUnnamedSessionLabel)
               : crumb.session_id.substr(0, kOriginIdChars);
}

// Where another member sits: "in <root> › … › <it>"; "" for the shown
// session's own question or one with no place to name.
std::string OriginPlace(const plugins::PromptOrigin& origin) {
    if (!origin.elsewhere || origin.path.size() < 2) return {};
    std::string where = "in ";
    for (std::size_t i = 0; i < origin.path.size(); ++i) {
        if (i > 0) where += " › ";
        where += CrumbLabel(origin.path[i], i == 0);
    }
    return where;
}

}  // namespace

std::string OriginLabel(std::string_view asker, const plugins::PromptOrigin& origin) {
    if (!origin.elsewhere) return {};
    // Untrusted words (a model wrote a launch's title): no control character
    // reaches the terminal.
    std::string label = "⤷ from ";
    label += asker.empty() ? std::string("another session") : StripControlChars(asker);
    if (!origin.path.empty() && !origin.path.back().title.empty()) {
        label += " › \"" +
                 TruncateUtf8Columns(StripControlChars(origin.path.back().title),
                                     kOriginTitleColumns) +
                 "\"";
    }
    return label;
}

ftxui::Elements OriginRows(std::string_view asker, const plugins::PromptOrigin& origin,
                           const Theme& theme) {
    using namespace ftxui;
    Elements rows;
    const std::string label = OriginLabel(asker, origin);
    if (label.empty()) return rows;
    // A badge on the tool color (ToolBadgeStyle): no prompt of the shown
    // session's own looks like this, whatever the theme.
    rows.push_back(hbox({text(" " + label + " ") | bold | ToolBadgeStyle(theme), filler()}));
    if (const std::string where = OriginPlace(origin); !where.empty()) {
        rows.push_back(paragraph(where) | color(theme.ColorFor("tool")));
    }
    return rows;
}


namespace {

// The answer list, numbered 1-4 in this order (PermissionChoice order).
struct PermissionChoiceRow {
    PermissionChoice choice;
    const char* label;
    const char* hint;
};
constexpr PermissionChoiceRow kPermissionChoices[] = {
    {PermissionChoice::Allow, "allow", "run it this once"},
    {PermissionChoice::Deny, "deny", "the assistant is told no and carries on"},
    {PermissionChoice::DenyWithMessage, "deny with message",
     "tell the assistant what to do instead"},
    {PermissionChoice::DenyAndStop, "deny and stop", "end the turn here"},
};
constexpr int kPermissionChoiceCount =
    static_cast<int>(sizeof(kPermissionChoices) / sizeof(kPermissionChoices[0]));

// Ephemeral modal state, component-owned (shared by the renderer and the
// event handler) -- the same lifetime rule as the request copy below.
//
// ONE unified cursor drives both the grant checkboxes and the answer list:
// [0, grant_count) is a grant row, [grant_count, grant_count+4) an answer.
// The two used to be independent (an FTXUI Container::Vertical's own
// internal selection for the checkboxes, a plain int here for the answers),
// reachable by disjoint input: arrows moved the answer only and never
// reached the checkboxes, while the checkboxes were Tab+Space/mouse-only and
// the answer rows had no hit box at all. A single cursor and a single
// CatchEvent (below) drive both keyboard and mouse for the whole modal, so
// every row is reachable every way.
struct PermissionModalState {
    explicit PermissionModalState(std::shared_ptr<const KeyTiming> timing)
        : guard(std::move(timing)) {}

    int cursor = 0;            // set to grant_count (Allow) once the request is known
    bool composing = false;    // the deny-with-message input is open
    TypingGuard guard;         // the typing guard (typing_guard.hpp)
    std::string message;
    // The whole modal, for a click that lands on no row: it arms the modal.
    ftxui::Box frame_box = kNoHitBox;
    // Per-row hit boxes, captured by `reflect()` during Render and read back
    // by the SAME CatchEvent on the next mouse event -- one path drives both
    // input methods, rather than delegating mouse handling to FTXUI's own
    // Checkbox components (which is what left the answer rows unclickable:
    // plain text has no hit box of its own).
    std::vector<ftxui::Box> grant_boxes;                                    // sized to grant_count
    std::vector<ftxui::Box> answer_boxes =
        std::vector<ftxui::Box>(std::size_t{kPermissionChoiceCount}, kNoHitBox);
};

std::string TrimmedMessage(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// The call's preview (a write's content, an edit's old/new text: "+ " and
// "- " lines, or plain text), tinted like a diff. Each line wraps under its
// own prefix and indentation -- paragraph() alone would drop the indent
// that makes code readable.
ftxui::Element PreviewBlock(const std::string& preview, const Theme& theme) {
    using namespace ftxui;
    Elements lines;
    std::size_t start = 0;
    while (start < preview.size()) {
        std::size_t end = preview.find('\n', start);
        if (end == std::string::npos) end = preview.size();
        std::string line;
        for (const char c : std::string_view(preview).substr(start, end - start)) {
            if (c == '\t') {
                line += "    ";
            } else {
                line += c;
            }
        }
        start = end + 1;
        Color tint = MutedColor(theme);
        std::size_t body_at = 0;
        if (line.rfind("+ ", 0) == 0) {
            tint = theme.ColorFor("diff_added");
            body_at = 2;
        } else if (line.rfind("- ", 0) == 0) {
            tint = theme.ColorFor("diff_removed");
            body_at = 2;
        }
        const std::size_t indent_end = line.find_first_not_of(' ', body_at);
        if (indent_end == std::string::npos) {
            lines.push_back(text(line) | color(tint));
            continue;
        }
        lines.push_back(hbox({text(line.substr(0, indent_end)),
                              paragraph(line.substr(indent_end)) | flex}) |
                        color(tint));
    }
    return vbox(std::move(lines)) | borderLight;
}

}  // namespace

ftxui::Component MakePermissionModal(const PendingPermission& request, GrantToggles& toggles,
                                     const plugins::WidgetKit& widgets, const Theme& theme,
                                     std::function<void(PermissionVerdict verdict)> on_answer,
                                     std::string asker, plugins::PromptOrigin origin,
                                     std::shared_ptr<const KeyTiming> timing) {
    using namespace ftxui;
    const auto origin_state =
        std::make_shared<std::pair<std::string, plugins::PromptOrigin>>(std::move(asker),
                                                                       std::move(origin));

    // The request is COPIED into component-owned state. RunTui passes a member
    // of a per-frame snapshot; binding a reference left the modal reading freed
    // memory on every frame after the one that built it. `theme` stays a
    // reference -- it is a RunTui local that provably outlives the modal.
    const auto request_state = std::make_shared<PendingPermission>(request);
    const auto state = std::make_shared<PermissionModalState>(std::move(timing));
    state->grant_boxes.assign(request.grants.size(), kNoHitBox);
    // Default cursor: the first ANSWER (Allow), not the first grant -- a
    // grant is an addition to Allow, never the default action itself.
    state->cursor = static_cast<int>(request.grants.size());

    // The deny-with-message line. Deliberately OUTSIDE the component tree:
    // the CatchEvent below forwards keys to it only while composing, so it can
    // never take focus (or keystrokes) from the list while it is not shown --
    // the "hidden choice" bug class the ask modal's input guards against.
    // Single-line: Return is the send key, never a newline.
    InputOption input_option;
    input_option.multiline = false;
    const auto input =
        Input(&state->message, "what should the assistant do instead?", input_option);

    // Sized for this request only when it is not already: the caller owns
    // the toggles so that ticked grants survive a rebuild of the modal, and
    // an unconditional assign wiped them on every one.
    if (toggles.selected.size() != request.grants.size()) {
        toggles.selected.assign(request.grants.size(), false);
    }

    // By value for EVERYTHING the closure outlives the factory -- including
    // the on_answer parameter: a `[&]` capture of it dangles the moment the
    // factory returns, which is exactly the first-frame crash class the
    // smoke run hit in the render lambdas. (The old comment claimed `request`
    // was a safe caller-owned reference; the snapshot refactor made it a
    // per-frame temporary instead. Copy, don't trust the caller's lifetime.)
    //
    // NO checkbox components: a grant row draws its own "[x]"/"[ ]" glyph
    // from `toggles.selected[i]` and reflects its own hit box, same as an
    // answer row below -- one rendering shape for every row, one CatchEvent
    // (below) driving all of them. This is also what makes "exactly one
    // focus anchor" true: FTXUI's Checkbox unconditionally tags its own
    // render with a DOM `focus` marker regardless of which one is current
    // (vendored ftxui/component/checkbox.cpp), so N checkboxes meant N
    // competing anchors inside the same scrolling yframe; with no Checkbox
    // components at all, the one `|= focus` applied below is the only one
    // that exists.
    auto body = Renderer([request_state, state, input, origin_state, &toggles, &widgets, &theme] {
        const PendingPermission& request = *request_state;
        const int grant_count = static_cast<int>(request.grants.size());
        state->guard.Sync();   // the keys typed before it showed; the footer's tick
        // Another member's question says so before anything else.
        Elements rows = OriginRows(origin_state->first, origin_state->second, theme);
        // The frame's title already says "permission": the tool leads, with
        // the plugin that owns it -- a tool name alone does not say whose.
        Elements head{text(request.tool_name) | bold | color(theme.ColorFor("attention"))};
        if (!request.plugin.empty()) head.push_back(text("  " + request.plugin) | Muted(theme));
        rows.push_back(hbox(std::move(head)));
        const std::size_t summary_row = rows.size();   // the scroll anchor below
        rows.push_back(paragraph(request.summary));
        if (!request.reason.empty()) {
            // Which rule is asking -- the answer to "why am I being asked
            // this?", and the line to edit to stop being asked.
            rows.push_back(paragraph("asking because " + request.reason) | Muted(theme));
        }
        if (!request.complete) {
            rows.push_back(paragraph(kLowerBoundNote) | color(theme.ColorFor("error")));
        }
        if (!request.preview.empty()) rows.push_back(PreviewBlock(request.preview, theme));

        // cursor_row is the grant row the unified cursor points at, if it
        // points at one (the answers are pinned, always in view) -- the
        // one candidate for the `|= focus` applied below.
        int cursor_row = -1;
        if (grant_count > 0) {
            rows.push_back(text("grants for this run (sent only with allow):") | Muted(theme));
            for (int i = 0; i < grant_count; ++i) {
                const bool checked =
                    static_cast<std::size_t>(i) < toggles.selected.size() && toggles.selected[i];
                // paragraph: a long binary path wraps instead of losing
                // the "· this run" that says how long, and where, the grant
                // holds: every session of the unit, until it ends.
                auto row = hbox({text(checked ? "[x] " : "[ ] "),
                                 paragraph("allow " + request.grants[i].label() +
                                           " · this run") |
                                     flex | color(theme.ColorFor("attention"))});
                row |= reflect(state->grant_boxes[i]);
                if (i == state->cursor) {
                    row |= bgcolor(theme.ColorFor("status_bar_bg"));
                    cursor_row = static_cast<int>(rows.size());
                }
                rows.push_back(std::move(row));
            }
        }

        // The answer list, Allow highlighted from the first frame (the
        // default). Pinned under the
        // scrolling content: a preview taller than the screen pushed the
        // four answers off it, and the user had to scroll before even
        // seeing what 1-4 mean.
        Elements answers;
        for (int i = 0; i < kPermissionChoiceCount; ++i) {
            const auto& choice = kPermissionChoices[i];
            const bool is_selected = grant_count + i == state->cursor;
            std::string hint = choice.hint;
            if (choice.choice == PermissionChoice::Allow && !request.grants.empty()) {
                hint = "this once, plus any grants ticked above";
            }
            // Marker and label bold TOGETHER: one styled span, so the marker
            // reads as part of the selected answer.
            auto label = hbox({text(is_selected ? "❯ " : "  "),
                               text(std::to_string(i + 1) + ". " + choice.label)});
            if (is_selected) label |= bold;
            // The hint gives way first on a narrow screen, never the label.
            auto row = hbox({std::move(label), text("  " + hint) | Muted(theme) | flex_shrink});
            row |= reflect(state->answer_boxes[static_cast<std::size_t>(i)]);
            answers.push_back(std::move(row));
        }
        if (state->composing) {
            answers.push_back(hbox({text("   message: "), input->Render() | flex}));
        }

        // The scroll anchor: the summary until the cursor is on a grant,
        // then that grant. The answers and the message line are pinned,
        // always in view. One anchor at a time: two `focus` markers would
        // fight over the frame's viewport.
        if (cursor_row < 0) {
            rows[summary_row] |= focus;
        } else {
            rows[cursor_row] |= focus;
        }

        // The footer only advertises affordances that actually do something:
        // tab is a dead key on a request with no grants to jump to, and
        // advertising it anyway just invites a press that does nothing.
        // Two-space separators, matching the pickers' own hint lines
        // (session_picker.cpp etc.).
        std::string footer_text;
        if (state->composing) {
            footer_text = "enter: deny with this message  ·  esc: back to the list";
        } else if (state->guard.typing()) {
            footer_text = "typing went here, not to the prompt  ·  pause or ↑/↓ to answer  ·  "
                          "esc: deny";
        } else if (grant_count > 0) {
            // Kept under the modal's 78 usable columns: a wrap could split an
            // affordance across two lines.
            footer_text = "↑/↓ 1-4: choose  ·  space: grant  ·  enter: pick  ·  "
                          "tab: grants/answers  ·  esc: deny";
        } else {
            footer_text = "↑/↓ 1-4: choose  ·  enter: confirm  ·  esc: deny";
        }

        // Content scrolls; the keyboard hints stay pinned below it -- visible
        // no matter how much content there is (the clipped-footer bug).
        // paragraph(), not text(): with every affordance listed, this line
        // can run past the modal's own width (interior padding narrows it
        // further) -- text() would silently clip the tail (the exact "toggle
        // grants" the user needs), paragraph() wraps onto a second line.
        return widgets.ModalFrame(theme, "permission", std::move(rows), std::move(answers),
                                  footer_text, client::ModalAccent::Attention) |
               reflect(state->frame_box);
    });
    // RunTui's on_answer reads toggles.GrantedKeys(request) -- the filtered
    // keys ride along from state it owns, so the modal never mints a key.
    // `on_answer` is captured BY VALUE: the CatchEvent outlives the factory
    // and a by-reference capture of the parameter was a dangling call.
    // `toggles` is captured BY REFERENCE deliberately: it is RunTui's own
    // GrantToggles, the same object on_answer's closure (built by the caller)
    // reads via GrantedKeys -- a copy here would toggle a box nobody reads.
    return CatchEvent(body, [on_answer, state, input, request_state, &toggles](Event event) {
        if (event == Event::CtrlC) return false;   // the root's turn-cancel
        // The host's frame wake-ups are not keys -- but one may be the
        // pause that arms it.
        if (event == Event::Custom) {
            state->guard.Sync();
            return false;
        }

        if (state->composing) {
            if (event == Event::Escape) {
                state->composing = false;   // back to the list; the text survives
                return true;
            }
            if (event == Event::Return) {
                std::string message = TrimmedMessage(state->message);
                if (message.empty()) {
                    on_answer({PermissionChoice::Deny, {}});
                } else {
                    on_answer({PermissionChoice::DenyWithMessage, std::move(message)});
                }
                return true;
            }
            // Everything else is typing.
            input->OnEvent(event);
            return true;
        }

        const int grant_count = static_cast<int>(request_state->grants.size());
        const int total = grant_count + kPermissionChoiceCount;

        // A CLICK is a deliberate, aimed action -- nobody clicks a row of a
        // prompt they have not seen -- so it acts at once, typing or not: a
        // grant toggles, an answer is picked. A click anywhere else in the
        // modal arms it (the user is looking at it now). Hover, motion and
        // other buttons are ignored outright: a passive move used to arm it.
        if (event.is_mouse()) {
            const auto& mouse = event.mouse();
            if (mouse.button != Mouse::Left || mouse.motion != Mouse::Pressed) return false;
            for (int i = 0; i < grant_count; ++i) {
                if (!state->grant_boxes[static_cast<std::size_t>(i)].Contain(mouse.x, mouse.y)) {
                    continue;
                }
                state->guard.Arm();
                state->cursor = i;
                toggles.selected[static_cast<std::size_t>(i)] =
                    !toggles.selected[static_cast<std::size_t>(i)];
                return true;
            }
            for (int i = 0; i < kPermissionChoiceCount; ++i) {
                if (!state->answer_boxes[static_cast<std::size_t>(i)].Contain(mouse.x, mouse.y)) {
                    continue;
                }
                state->guard.Arm();
                state->cursor = grant_count + i;
                switch (kPermissionChoices[i].choice) {
                    case PermissionChoice::Allow: on_answer({PermissionChoice::Allow, {}}); break;
                    case PermissionChoice::Deny: on_answer({PermissionChoice::Deny, {}}); break;
                    case PermissionChoice::DenyWithMessage: state->composing = true; break;
                    case PermissionChoice::DenyAndStop:
                        on_answer({PermissionChoice::DenyAndStop, {}});
                        break;
                }
                return true;
            }
            if (!state->frame_box.Contain(mouse.x, mouse.y)) return false;
            state->guard.Arm();
            return true;
        }

        // Escape denies, even as the first key and mid-sentence: denying an
        // unseen prompt is always the safe outcome.
        if (event == Event::Escape) {
            on_answer({PermissionChoice::Deny, {}});
            return true;
        }
        // Nobody types an arrow or Tab into a sentence: they arm it at once.
        if (event == Event::ArrowUp || event == Event::ArrowDown) {
            state->guard.Arm();
            const int step = event == Event::ArrowUp ? -1 : 1;
            state->cursor = std::clamp(state->cursor + step, 0, total - 1);
            return true;
        }
        if (event == Event::Tab || event == Event::TabReverse) {
            state->guard.Arm();
            // Jumps to the START of the other section -- the fast way across
            // a long grants list -- rather than stepping row by row. A quiet
            // no-op with nothing to jump to (no grants offered): the footer
            // already does not advertise it in that case.
            if (grant_count > 0) {
                state->cursor = state->cursor < grant_count ? grant_count : 0;
            }
            return true;
        }

        // Enter acts on whatever the cursor points at: toggle a grant, or
        // pick an answer. Space only ever toggles a grant -- between words it
        // is the likeliest key to land here unread, so on an answer row it is
        // typing. Digits pick an answer directly.
        int pick = -1;             // an answer index, once resolved below
        bool toggle_grant = false;
        if (event == Event::Return) {
            if (state->cursor < grant_count) {
                toggle_grant = true;
            } else {
                pick = state->cursor - grant_count;
            }
        } else if (event == Event::Character(" ") && state->cursor < grant_count) {
            toggle_grant = true;
        } else if (event.is_character() && event.character().size() == 1) {
            const char c = event.character()[0];
            if (c >= '1' && c < '1' + kPermissionChoiceCount) pick = c - '1';
        }
        // THE TYPING GUARD: while the user is typing, every key -- its own
        // included, and the sentence's Enter -- is text meant for somewhere
        // else; so is any key that is none of its own (and it starts the
        // quiet window again). Taken, answering nothing.
        if (!state->guard.Key(pick >= 0 || toggle_grant)) return true;

        if (toggle_grant) {
            const auto idx = static_cast<std::size_t>(state->cursor);
            if (idx < toggles.selected.size()) toggles.selected[idx] = !toggles.selected[idx];
            return true;
        }
        if (pick < 0) return true;   // unreachable: an own key is a toggle or a pick
        state->cursor = grant_count + pick;

        switch (kPermissionChoices[pick].choice) {
            case PermissionChoice::Allow:
                on_answer({PermissionChoice::Allow, {}});
                break;
            case PermissionChoice::Deny:
                on_answer({PermissionChoice::Deny, {}});
                break;
            case PermissionChoice::DenyWithMessage:
                state->composing = true;   // answered on the input's Enter
                break;
            case PermissionChoice::DenyAndStop:
                on_answer({PermissionChoice::DenyAndStop, {}});
                break;
        }
        return true;
    });
}

namespace {

struct ConfirmationModalState {
    explicit ConfirmationModalState(std::shared_ptr<const KeyTiming> timing)
        : guard(std::move(timing)) {}

    TypingGuard guard;   // the typing guard (typing_guard.hpp)
    // A navigation key, a click or an Enter has touched it: the frame follows
    // the buttons, and (no safe option) an Enter confirms.
    bool touched = false;
    // An Enter the no-safe-option rule held back (below): the footer says
    // one more confirms, or the dialog looked frozen.
    bool enter_held = false;
    ftxui::Box frame_box = kNoHitBox;   // the whole modal, for a click
};

}  // namespace

ftxui::Component MakeConfirmationModal(const PendingConfirmation& request,
                                       const plugins::WidgetKit& widgets, const Theme& theme,
                                       std::function<void(std::string chosen)> on_answer,
                                       std::string asker, plugins::PromptOrigin origin,
                                       std::shared_ptr<const KeyTiming> timing) {
    using namespace ftxui;
    const auto origin_state =
        std::make_shared<std::pair<std::string, plugins::PromptOrigin>>(std::move(asker),
                                                                       std::move(origin));

    // Same rule as the permission modal: the request is COPIED (RunTui passes
    // per-frame snapshot members), the callback captured by value.
    const auto request_state = std::make_shared<PendingConfirmation>(request);

    // The asker names the option that backs out (safe_option); a request
    // without one -- every option acts -- has no Escape answer (below), so the
    // footer must not advertise one. Never guessed from an option's wording.
    const std::string cancel_option = request_state->safe_option;
    const bool has_cancel =
        !cancel_option.empty() &&
        std::find(request_state->options.begin(), request_state->options.end(), cancel_option) !=
            request_state->options.end();

    Components option_components;
    for (const auto& option : request.options) {
        option_components.push_back(Button(option, [option, on_answer] { on_answer(option); }));
    }
    auto buttons = ftxui::Container::Horizontal(std::move(option_components));
    const auto buttons_val = buttons;   // outlives the factory: by value
    // Default keyboard focus off the destructive option: Container defaults
    // ActiveChild() to index 0, and the real call sites (close/quit's
    // "close anyway", the picker's "delete") put the destructive action
    // FIRST -- a reflexive Enter as the modal opens fired it with no arming
    // delay. A request with no safe option has no single safe default and is
    // left at index 0, behind the held first Enter below.
    if (has_cancel) {
        for (std::size_t i = 0; i < request_state->options.size(); ++i) {
            if (request_state->options[i] == cancel_option) {
                buttons_val->SetActiveChild(buttons_val->ChildAt(static_cast<int>(i)));
                break;
            }
        }
    }
    const auto state = std::make_shared<ConfirmationModalState>(std::move(timing));
    auto body = Renderer(buttons, [buttons_val, request_state, has_cancel, cancel_option, &widgets,
                                   &theme, state, origin_state] {
        const PendingConfirmation& request = *request_state;
        state->guard.Sync();   // the keys typed before it showed; the footer's tick
        Elements rows = OriginRows(origin_state->first, origin_state->second, theme);
        rows.push_back(text(request.title) | bold | color(theme.ColorFor("attention")));
        rows.push_back(paragraph(request.detail));
        auto button_row = buttons_val->Render() | hcenter;
        if (state->touched) button_row |= focus;   // frame follows the buttons once touched
        rows.push_back(std::move(button_row));
        // Content scrolls; the key hints stay pinned below it. Every key
        // that answers is named: with only "esc: cancel" (or, with no safe
        // option, nothing) nobody learned ←/→ and Enter. Escape is named by
        // the option it picks; no esc hint when the request names no safe
        // option -- see the CatchEvent below.
        const std::string esc = has_cancel ? "  ·  esc: " + cancel_option : "";
        std::string footer = state->enter_held ? "enter again: confirm  ·  ←/→: choose" + esc
                                               : "←/→: choose  ·  enter: confirm" + esc;
        if (state->guard.typing()) {
            footer = "typing went here, not to the prompt  ·  pause or ←/→ to answer" + esc;
        }
        return widgets.ModalFrame(theme, "confirm", std::move(rows), {}, footer,
                                  client::ModalAccent::Attention) |
               size(WIDTH, LESS_THAN, kConfirmModalMaxWidth) | reflect(state->frame_box);
    });
    // Escape picks the safe option when the request names one: the
    // destructive confirms do, and the picker/permission modals already honor
    // Escape -- the inconsistency made the most destructive dialogs the only
    // ones without a keyboard out.
    //
    // The typing guard (typing_guard.hpp) holds the Enter that ends a
    // sentence typed as the modal opens: it confirms nothing. Without a safe
    // option focus starts on the first answer -- often the destructive one
    // -- so the first Enter on an untouched modal only arms it ("enter
    // again"), as it always has.
    return CatchEvent(body, [on_answer, has_cancel, cancel_option, state](const Event& event) {
        if (event == Event::CtrlC) return false;   // the root's turn-cancel
        if (event == Event::Custom) {
            state->guard.Sync();   // not a key; maybe the pause that arms it
            return false;
        }
        // A click in the modal arms it; a button under it answers (the
        // buttons' own mouse handling -- a click is aimed, never typing), so
        // the click goes on to them.
        if (event.is_mouse()) {
            Event copy = event;   // mouse() is not const
            const auto& mouse = copy.mouse();
            if (mouse.button == Mouse::Left && mouse.motion == Mouse::Pressed &&
                state->frame_box.Contain(mouse.x, mouse.y)) {
                state->guard.Arm();
                state->touched = true;
            }
            return false;
        }
        if (event == Event::Escape) {
            if (!has_cancel) return false;   // no cancel option: Escape is not an answer
            on_answer(cancel_option);
            return true;
        }
        if (event == Event::ArrowLeft || event == Event::ArrowRight || event == Event::Tab ||
            event == Event::TabReverse) {
            state->guard.Arm();
            state->touched = true;
            state->enter_held = false;
            return false;   // the buttons move their focus
        }
        if (event != Event::Return) {
            // No character is one of its keys: every other key is typing,
            // taken and answering nothing.
            state->guard.Key(/*own=*/false);
            return true;
        }
        if (!state->guard.Key(/*own=*/true)) return true;   // the sentence's Enter
        const bool touched = state->touched;
        state->touched = true;
        state->enter_held = !has_cancel && !touched;
        if (state->enter_held) return true;
        return false;   // the focused button answers
    });
}

std::vector<plugins::DeclaredAction> BatchActions() {
    return {
        // Digits, as the permission modal's answers: 1 allows, 2 denies.
        {kBatchAllow, "1", "approvals: allow the one under the cursor"},
        {kBatchDeny, "2", "approvals: deny the one under the cursor"},
        {kBatchAllowAll, "3", "approvals: allow every one still waiting"},
        {kBatchDenyAll, "4", "approvals: deny every one still waiting"},
        {kBatchGrant, "space", "approvals: also allow what it offers for this run"},
        {kBatchOpen, "enter", "approvals: open it in its own prompt"},
    };
}

namespace {

// U+00A0: wraps as a letter, draws as a space.
constexpr const char* kNoBreakSpace = "\u00a0";

struct BatchModalState {
    explicit BatchModalState(std::shared_ptr<const KeyTiming> timing) : guard(std::move(timing)) {}

    std::vector<BatchItem> items;
    std::vector<BatchMark> marks;
    std::deque<bool> grant;            // per item: its offers ticked for the run
    std::vector<ftxui::Box> boxes;     // per item, for clicks
    ftxui::Box frame_box = kNoHitBox;  // the whole list, for a click on no item
    int cursor = 0;
    TypingGuard guard;                 // the typing guard (typing_guard.hpp)
    bool touched = false;              // moved (or carried): the frame follows the cursor
};

bool Pending(const BatchModalState& state, int i) {
    return state.marks[static_cast<std::size_t>(i)] == BatchMark::Pending;
}

// The next item still waiting after `from` (wrapping), or `from` itself.
int NextPending(const BatchModalState& state, int from) {
    const int count = static_cast<int>(state.items.size());
    for (int step = 1; step <= count; ++step) {
        const int i = (from + step) % count;
        if (Pending(state, i)) return i;
    }
    return from;
}

std::vector<std::string> OfferKeys(const PendingPermission& request) {
    std::vector<std::string> keys;
    for (const auto& offer : request.grants) keys.push_back(offer.key());
    return keys;
}

BatchAnswer AnswerFor(const BatchModalState& state, int i, bool allow) {
    const auto index = static_cast<std::size_t>(i);
    BatchAnswer answer{state.items[index].request.request_id, allow, {}};
    if (allow && state.grant[index]) answer.granted_keys = OfferKeys(state.items[index].request);
    return answer;
}

std::string GrantLine(const PendingPermission& request) {
    std::string line = "allow ";
    for (std::size_t i = 0; i < request.grants.size(); ++i) {
        if (i > 0) line += ", ";
        line += request.grants[i].label();
    }
    return line + " · this run";
}

// The preview's first lines, and whether it has more. Bytes are capped too:
// one long line (a minified file) would otherwise wrap into a screenful.
std::pair<std::string, bool> PreviewHead(const std::string& preview) {
    std::size_t at = 0;
    std::size_t end = preview.size();
    bool more = false;
    for (std::size_t line = 0; line < kBatchPreviewLines; ++line) {
        at = preview.find('\n', at);
        if (at == std::string::npos) break;
        ++at;
        if (line + 1 == kBatchPreviewLines) {
            end = at - 1;
            more = at < preview.size();   // a last line break alone is not more
        }
    }
    if (end > kBatchPreviewBytes) {
        end = common::Utf8FloorToBoundary(preview, kBatchPreviewBytes);
        more = true;
    }
    return {preview.substr(0, end), more};
}

}  // namespace

ftxui::Component MakePermissionBatchModal(std::vector<BatchItem> items,
                                          const plugins::ActionKeys* keys,
                                          const plugins::WidgetKit& widgets, const Theme& theme,
                                          std::function<void(BatchReply reply)> on_reply,
                                          std::shared_ptr<BatchCarry> carry,
                                          const BatchCarry* from,
                                          std::shared_ptr<const KeyTiming> timing) {
    using namespace ftxui;
    const auto state = std::make_shared<BatchModalState>(std::move(timing));
    state->items = std::move(items);
    state->marks.assign(state->items.size(), BatchMark::Pending);
    state->grant.assign(state->items.size(), false);
    state->boxes.assign(state->items.size(), kNoHitBox);
    if (from != nullptr) {
        if (from->typing) state->guard.CarryTyping();
        for (std::size_t i = 0; i < state->items.size(); ++i) {
            const PendingPermission& request = state->items[i].request;
            const auto ticked = from->ticked.find(request.request_id);
            state->grant[i] = !request.grants.empty() && ticked != from->ticked.end() &&
                              ticked->second == OfferKeys(request);
            if (!from->armed || request.request_id != from->cursor) continue;
            state->cursor = static_cast<int>(i);
            state->touched = true;
            state->guard.Arm();
        }
    }
    // What this list would leave the one that replaces it, as it is now.
    // Only a tick on an item still waiting: an answered one is not asked
    // again by the list that follows.
    const auto note_carry = [state, carry] {
        if (carry == nullptr || state->items.empty()) return;
        const auto at = static_cast<std::size_t>(
            std::clamp(state->cursor, 0, static_cast<int>(state->items.size()) - 1));
        carry->cursor = state->items[at].request.request_id;
        carry->armed = state->guard.armed();
        carry->typing = state->guard.typing();
        carry->ticked.clear();
        for (std::size_t i = 0; i < state->items.size(); ++i) {
            if (state->grant[i] && Pending(*state, static_cast<int>(i))) {
                const PendingPermission& request = state->items[i].request;
                carry->ticked.emplace(request.request_id, OfferKeys(request));
            }
        }
    };
    note_carry();

    // The key bound to an action, for the hints ("" unbound: not listed).
    const auto key_for = [keys](const char* action) -> std::string {
        if (keys != nullptr) return keys->KeyFor(action);
        for (const auto& declared : BatchActions()) {
            if (declared.id == action) return declared.default_key;
        }
        return {};
    };
    const auto matches = [keys](const char* action, const Event& event) {
        if (keys != nullptr) return keys->Matches(action, event);
        for (const auto& declared : BatchActions()) {
            if (declared.id != action) continue;
            for (const auto& candidate : minimal::client::ParseKeySpec(declared.default_key)) {
                if (candidate == event) return true;
            }
        }
        return false;
    };
    // The row runs past the modal's width and wraps: each "key: words" is
    // held together by no-break spaces, so it wraps only between two hints
    // ("space:" at a line's end, "grant" at the next one's start, otherwise).
    std::string footer;
    const auto hint = [&footer](const std::string& key, std::string_view words) {
        if (key.empty()) return;
        std::string joined = key + ":" + kNoBreakSpace;
        for (const char c : words) {
            if (c == ' ') {
                joined += kNoBreakSpace;
            } else {
                joined += c;
            }
        }
        footer += (footer.empty() ? "" : "  ·  ") + joined;
    };
    hint("↑/↓", "move");
    hint(key_for(kBatchAllow), "allow");
    hint(key_for(kBatchDeny), "deny");
    hint(key_for(kBatchAllowAll), "allow all");
    hint(key_for(kBatchDenyAll), "deny all");
    hint(key_for(kBatchGrant), "grant");
    hint(key_for(kBatchOpen), "open");
    hint("esc", "deny all");

    auto body = Renderer([state, footer, note_carry, &widgets, &theme] {
        state->guard.Sync();   // the keys typed before it showed; the footer's tick
        note_carry();
        const int count = static_cast<int>(state->items.size());
        int waiting = 0;
        for (int i = 0; i < count; ++i) waiting += Pending(*state, i) ? 1 : 0;
        Elements rows;
        rows.push_back(text(std::to_string(waiting) + " of " + std::to_string(count) +
                            " waiting -- answer each, or all at once") |
                       bold | color(theme.ColorFor("attention")));
        int cursor_row = 0;
        for (int i = 0; i < count; ++i) {
            const auto index = static_cast<std::size_t>(i);
            const BatchItem& item = state->items[index];
            const bool at_cursor = i == state->cursor;
            Element mark;
            switch (state->marks[index]) {
                case BatchMark::Pending: mark = text("· "); break;
                case BatchMark::Allowed: mark = text("✓ ") | color(theme.ColorFor("success")); break;
                case BatchMark::Denied: mark = text("✗ ") | color(theme.ColorFor("error")); break;
                case BatchMark::Opened: mark = text("↗ ") | Muted(theme); break;
            }
            Elements head{text(at_cursor ? "❯ " : "  "), mark};
            // Another member's request is marked here as in its own prompt:
            // never read as the shown session's.
            const std::string origin = OriginLabel(item.asker, item.origin);
            if (!origin.empty()) {
                head.push_back(text(" " + origin + " ") | bold | ToolBadgeStyle(theme));
                head.push_back(text(" "));
            }
            head.push_back(text(item.request.tool_name) | bold |
                           color(theme.ColorFor("attention")));
            if (!item.request.plugin.empty()) {
                head.push_back(text("  " + item.request.plugin) | Muted(theme));
            }
            Elements block{hbox(std::move(head))};
            // Where it sits, on every item: two children may share a title.
            if (const std::string where = OriginPlace(item.origin); !where.empty()) {
                block.push_back(hbox({text("    "),
                                      paragraph(where) | color(theme.ColorFor("tool")) | flex}));
            }
            block.push_back(hbox({text("    "), paragraph(item.request.summary) | flex}));
            const bool pending = Pending(*state, i);
            if (at_cursor && pending) {
                if (!item.request.reason.empty()) {
                    block.push_back(hbox({text("    "),
                                          paragraph("asking because " + item.request.reason) |
                                              Muted(theme) | flex}));
                }
                if (!item.request.complete) {
                    // The lower-bound obligation, here as in the full prompt.
                    block.push_back(hbox({text("    "), paragraph(kLowerBoundNote) |
                                                             color(theme.ColorFor("error")) |
                                                             flex}));
                }
                if (!item.request.preview.empty()) {
                    const auto [preview, more] = PreviewHead(item.request.preview);
                    block.push_back(hbox({text("    "), paragraph(preview) | Muted(theme) | flex}));
                    if (more) {
                        block.push_back(text("    … the rest in its own prompt (open)") |
                                        Muted(theme));
                    }
                }
            }
            if (pending && !item.request.grants.empty() && (at_cursor || state->grant[index])) {
                // Ticked grants show on every row: allow all sends them too.
                block.push_back(hbox({text(state->grant[index] ? "    [x] " : "    [ ] "),
                                      paragraph(GrantLine(item.request)) | flex |
                                          color(theme.ColorFor("attention"))}));
            }
            Element row = vbox(std::move(block)) | reflect(state->boxes[index]);
            if (at_cursor) {
                row |= bgcolor(theme.ColorFor("status_bar_bg"));
                cursor_row = static_cast<int>(rows.size());
            }
            rows.push_back(std::move(row));
        }
        if (state->touched) rows[static_cast<std::size_t>(cursor_row)] |= focus;
        else rows.front() |= focus;
        const std::string shown_footer =
            state->guard.typing()
                ? "typing went here, not to the prompt  ·  pause or ↑/↓ to answer  ·  esc: deny all"
                : footer;
        return widgets.ModalFrame(theme, "approvals", std::move(rows), {}, shown_footer,
                                  client::ModalAccent::Attention) |
               reflect(state->frame_box);
    });

    const auto handle = [state, on_reply, matches](const Event& event) {
        if (event == Event::CtrlC) return false;   // the root's turn-cancel
        if (event == Event::Custom) {
            state->guard.Sync();   // not a key; maybe the pause that arms it
            return false;
        }
        const int count = static_cast<int>(state->items.size());
        if (count == 0) return false;

        const auto answer = [&](std::vector<int> which, bool allow) {
            BatchReply reply;
            for (const int i : which) {
                if (!Pending(*state, i)) continue;
                state->marks[static_cast<std::size_t>(i)] =
                    allow ? BatchMark::Allowed : BatchMark::Denied;
                reply.answers.push_back(AnswerFor(*state, i, allow));
            }
            if (reply.answers.empty()) return;
            state->cursor = NextPending(*state, state->cursor);
            on_reply(std::move(reply));
        };
        const auto all = [count] {
            std::vector<int> every;
            for (int i = 0; i < count; ++i) every.push_back(i);
            return every;
        };

        // A click moves the cursor: navigation only, never an answer -- the
        // list's rows are dense, and a mis-aimed click must not allow. A
        // click anywhere in the list arms it.
        if (event.is_mouse()) {
            Event copy = event;
            const auto& mouse = copy.mouse();
            if (mouse.button != Mouse::Left || mouse.motion != Mouse::Pressed) return false;
            for (int i = 0; i < count; ++i) {
                if (!state->boxes[static_cast<std::size_t>(i)].Contain(mouse.x, mouse.y)) continue;
                state->cursor = i;
                state->touched = true;
                state->guard.Arm();
                return true;
            }
            if (!state->frame_box.Contain(mouse.x, mouse.y)) return false;
            state->guard.Arm();
            return true;
        }

        // Escape denies every item, even as the first key: denying what was
        // never read is the safe outcome.
        if (event == Event::Escape) {
            answer(all(), /*allow=*/false);
            return true;
        }
        // Nobody types an arrow or Tab into a sentence: they arm it at once.
        if (event == Event::ArrowUp || event == Event::TabReverse) {
            state->guard.Arm();
            state->touched = true;
            state->cursor = std::max(0, state->cursor - 1);
            return true;
        }
        if (event == Event::ArrowDown || event == Event::Tab) {
            state->guard.Arm();
            state->touched = true;
            state->cursor = std::min(count - 1, state->cursor + 1);
            return true;
        }
        const char* action = nullptr;
        for (const char* id : {kBatchAllow, kBatchDeny, kBatchAllowAll, kBatchDenyAll, kBatchGrant,
                               kBatchOpen}) {
            if (matches(id, event)) {
                action = id;
                break;
            }
        }
        // THE TYPING GUARD (the permission modal's): while the user is
        // typing every key is text meant elsewhere, an action key too, so
        // prose that starts with one answers nothing; so is any key that is
        // none of the list's. Taken, answering nothing.
        if (!state->guard.Key(action != nullptr)) return true;
        state->touched = true;   // the frame follows the cursor its answers move

        const std::string_view id = action;
        const int at = state->cursor;
        if (id == kBatchAllow) {
            answer({at}, true);
        } else if (id == kBatchDeny) {
            answer({at}, false);
        } else if (id == kBatchAllowAll) {
            answer(all(), true);
        } else if (id == kBatchDenyAll) {
            answer(all(), false);
        } else if (id == kBatchGrant) {
            const auto index = static_cast<std::size_t>(at);
            if (Pending(*state, at) && !state->items[index].request.grants.empty()) {
                state->grant[index] = !state->grant[index];
            }
        } else if (id == kBatchOpen && Pending(*state, at)) {
            state->marks[static_cast<std::size_t>(at)] = BatchMark::Opened;
            const std::string request_id = state->items[static_cast<std::size_t>(at)].request.request_id;
            state->cursor = NextPending(*state, at);
            on_reply(BatchReply{{}, request_id});
        }
        return true;
    };
    return CatchEvent(body, [handle, note_carry](const Event& event) {
        const bool taken = handle(event);
        note_carry();
        return taken;
    });
}

}  // namespace minimal::client::consent_prompts
