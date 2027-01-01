#pragma once

// The "ask" prompt renderer: the modal for the server tool-ask plugin's
// `ask_user` questions. The wire shapes are tool-ask's (see
// plugins/server/tool-ask/ask_types.hpp); core relays them as opaque JSON.

#include <functional>
#include <string>
#include <vector>

#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/dom/elements.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "minimal/client/sdk/theme.hpp"

namespace minimal::ask_view {

struct AskOption {
    std::string label;
    std::string description;
};

struct AskQuestion {
    std::string question;
    std::string header;
    std::vector<AskOption> options;
    bool multiple = false;
    bool allow_other = true;
};

// Throws std::invalid_argument on a payload that is not an ask request -- the
// host then answers the prompt UNAVAILABLE rather than drawing half a modal.
std::vector<AskQuestion> ParsePayload(const nlohmann::json& payload);

// The keys the modal borrows from the host's keymap.
struct AskKeys {
    // The prompt's "prompt.newline" binding: every encoding ParseKeySpec
    // gives its spec, and the spec itself for the hint. Empty: the text line
    // takes newlines only from a paste.
    std::vector<ftxui::Event> newline;
    std::string newline_name;
};

// The keymap's "prompt.newline", resolved through `ui` (null: no keymap,
// no newline key).
AskKeys ResolveAskKeys(const minimal::client::plugins::HostUi* ui);

// The modal. Keys, while editing:
//   Enter      on a single-pick list: pick the highlighted row, then move to
//              the next question (or into the free-text line for "Type your
//              own answer"); on a checkbox list: next question, or into the
//              text line while "Type your own answer" is ticked and empty; on
//              the text line: next question (blank: it stays). Past the last question: the
//              review list -- except a lone single-pick question, which
//              submits at once.
//   newline    (keys.newline, the prompt's newline key) in the text line: a
//              line break. A bracketed paste keeps its own line breaks and
//              tabs; nothing in it is a key but Esc, which ends it (a paste
//              whose end marker another modal swallowed), and Ctrl+C.
//   1-9        single pick: pick that row and move on, as Enter; checkbox:
//              toggle it.
//   Tab        next question, leaving this one as it is (skip), from the
//              list or the text line; past the last, always the review list.
//   space      pick/toggle the highlighted row.
//   Esc        in the text line: back to its list. Elsewhere: dismiss -- a
//              second Esc is required once anything is answered.
//   click      pick (or toggle) that row; the cursor follows. Pointer motion
//              and the wheel do nothing.
// The highlight is the cursor, shown only in the focused question; a pick is
// its marker. In review: Enter submits, Esc goes back to editing. Ctrl+C always passes
// through to the host's turn-cancel. `asker` names who is asking ("" = the
// main agent); `origin` says which member of the tab's unit -- a member the
// chat is not showing is marked under the title (OriginLine).
ftxui::Component MakeAskModal(std::vector<AskQuestion> questions, std::string asker,
                              const minimal::client::Theme& theme,
                              const minimal::client::plugins::WidgetKit& widgets,
                              std::function<void(minimal::client::plugins::PromptReply)> on_reply,
                              AskKeys keys = {},
                              minimal::client::plugins::PromptOrigin origin = {});

// The origin line of a question another member of the unit asks:
// `⤷ from <asker> › "<its title>"` ("" when the shown session asks), and its
// place, `in <root> › … › <it>` ("" when the shown session asks, or the path
// names no session above it).
std::string OriginLine(std::string_view asker, const minimal::client::plugins::PromptOrigin& origin);
std::string OriginPlace(const minimal::client::plugins::PromptOrigin& origin);

// One option row: the marker says whether it is picked; the label, wrapped,
// wears the selection styling only when `cursor` (the row the keys act on,
// in the focused question -- never a pick, which is the marker's job); the
// description wraps dimmed beneath it.
ftxui::Element WrappedOptionEntry(const std::string& label, bool picked, bool cursor,
                                  const char* marker_on, const char* marker_off,
                                  const std::string& description,
                                  const ftxui::Decorator& selection,
                                  const ftxui::Decorator& muted);

class AskPromptRenderer final : public minimal::client::plugins::PromptRenderer {
public:
    // `widgets`: the host's kit, for the modal chrome (non-null; host-owned).
    // `ui`: the host's reads, for the keymap (null: none; host-owned).
    explicit AskPromptRenderer(const minimal::client::plugins::WidgetKit* widgets,
                               const minimal::client::plugins::HostUi* ui = nullptr)
        : widgets_(widgets), ui_(ui) {}
    std::string_view kind() const override { return "ask"; }
    ftxui::Component Make(
        const minimal::client::plugins::PromptView& prompt, const minimal::client::Theme& theme,
        std::function<void(minimal::client::plugins::PromptReply)> on_reply) const override;

private:
    const minimal::client::plugins::WidgetKit* widgets_;
    const minimal::client::plugins::HostUi* ui_;
};

}  // namespace minimal::ask_view
