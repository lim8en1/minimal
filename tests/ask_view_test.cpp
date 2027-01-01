// The ask-view client plugin: the "ask" prompt renderer (the modal ask_user
// parks on) and the "ask" display renderer (its transcript row). The plugin's
// sources compile straight into the test binary, like the other bundled
// client plugins' pure parts.
//
// Navigation notes (ftxui semantics, worth writing down because the tests are
// the contract): a radiobox CONSUMES arrows to move its highlight and commits
// on space; the modal commits on Enter too (the radiobox never sees Enter).
// An ArrowDown past a list's last row bubbles out to the next widget.

#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "answer_field.hpp"   // and the plugin's policy.hpp (kAnswerMaxRows)
#include "ask_display.hpp"
#include "ask_modal.hpp"
#include "md4c_engine.hpp"
#include "chat_renderers_fixture.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/plugins/core_registrations.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/state.hpp"
#include "chat_view_fixture.hpp"

using namespace minimal::client;
using namespace minimal_test;
using namespace minimal::testing;
using minimal::ask_view::AskQuestion;
using minimal::ask_view::MakeAskModal;
namespace ftx = ftxui;
namespace v1 = minimal::v1;

namespace {

Theme TestTheme() { return Theme::Parse(R"({"name":"test","colors":{}})", ColorDepth::Truecolor); }

AskQuestion Q(const std::string& header, const std::string& question,
              const std::vector<std::string>& labels, bool multiple = false) {
    AskQuestion q;
    q.header = header;
    q.question = question;
    q.multiple = multiple;
    for (const auto& label : labels) q.options.push_back({label, ""});
    return q;
}

// Every reply the modal sent.
struct Replies {
    std::vector<plugins::PromptReply> sent;
    std::function<void(plugins::PromptReply)> sink() {
        return [this](plugins::PromptReply r) { sent.push_back(std::move(r)); };
    }
    const nlohmann::json& slot(std::size_t i) const {
        return sent.back().answer.at("answers").at(i);
    }
};

}  // namespace

// --- rendering ---------------------------------------------------------------

TEST_CASE("ask modal: every question renders, numbered when there are several",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"}),
                               Q("Scope", "how much scope?", {"small", "large"})},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    const auto frame = RenderFrame(modal);
    CHECK(frame.find("1/2  Approach") != std::string::npos);
    CHECK(frame.find("which approach?") != std::string::npos);
    CHECK(frame.find("2/2  Scope") != std::string::npos);
    CHECK(frame.find("how much scope?") != std::string::npos);
    CHECK(frame.find("1. small") != std::string::npos);
    CHECK(frame.find("2. large") != std::string::npos);
    CHECK(frame.find("the assistant asks") != std::string::npos);
    CHECK(frame.find("2 questions") != std::string::npos);
}

TEST_CASE("ask modal: a subagent's ask names the agent", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Scope", "which scope?", {"a"})}, "review", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    CHECK(RenderFrame(modal).find("review asks") != std::string::npos);
}

TEST_CASE("ask modal: long option descriptions and headers wrap instead of clipping",
          "[ask_view]") {
    const auto theme = TestTheme();
    auto single = Q("A header long enough to need wrapping ENDMARKZERO", "which approach?",
                    {"Trace lease path", "Quick check"});
    single.options[0].description =
        "Trace unrequested lease and durable-handle state machine transitions across the "
        "reconnect path to find where the grant silently outlives its lease token ENDMARKONE";
    auto multi = Q("Zones", "which zones?", {"zone A", "zone B"}, /*multiple=*/true);
    multi.options[0].description =
        "Identify the zone backing the buffer and size the free-list scan so the checker "
        "does not walk pages the allocator has already reclaimed ENDMARKTWO";
    Replies replies;
    auto modal = MakeAskModal({single, multi}, "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    const auto frame = RenderFrame(modal, 60, 50);
    CHECK(frame.find("ENDMARKZERO") != std::string::npos);
    CHECK(frame.find("ENDMARKONE") != std::string::npos);
    CHECK(frame.find("ENDMARKTWO") != std::string::npos);
}

// --- picking -----------------------------------------------------------------

TEST_CASE("ask modal: Enter picks the highlighted row -- row 0 included", "[ask_view]") {
    // Regression: FTXUI's render-time clamp already made row 0 "selected",
    // so its on_change never fired and a deliberate pick of row 0 read as
    // unanswered. And Enter used to go to review without picking anything.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    RenderFrame(modal);   // the clamp
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    // A lone single-pick question submits at once -- no review step.
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_ANSWERED);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"one"}));
}

TEST_CASE("ask modal: an answer the host could not send can be given again", "[ask_view]") {
    // The host keeps the prompt -- and this same component -- up when its
    // send is refused (a stalled stream); the next answer is the retry and
    // must reach on_reply, not be swallowed by an "already replied" latch.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 2);
    CHECK(replies.sent[1].outcome == v1::PROMPT_OUTCOME_ANSWERED);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"one"}));
}

TEST_CASE("ask modal: space on the clamped row 0 records a pick", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"}),
                               Q("Scope", "which scope?", {"a", "b"}, /*multiple=*/true)},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));
    REQUIRE(SendEvent(modal, ftx::Event::Tab));      // on to question 2, untouched
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // question 2 -> review
    CHECK(RenderFrame(modal).find("-> one") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // submit
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"one"}));
}

TEST_CASE("ask modal: digit keys pick a single row and toggle checkboxes", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two", "three"}),
                               Q("Zones", "which zones?", {"A", "B", "C"}, /*multiple=*/true)},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // pick "three", on to question 2
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // toggle A
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // toggle C
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // -> review
    REQUIRE(replies.sent.empty());
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // submit
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"three"}));
    CHECK(replies.slot(1).at("selected") == nlohmann::json::array({"A", "C"}));
}

TEST_CASE("ask modal: after stray text, digits and Enter are text until an arrow",
          "[ask_view][type_ahead]") {
    // A question popping up mid-sentence: the rest of the sentence and its
    // Enter must not pick, advance or submit.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two", "three"})}, "",
                              theme, minimal_test::CoreWidgetKit(), replies.sink());
    RenderFrame(modal);
    for (const char* key : {"o", "k", " ", "2"}) {
        REQUIRE(SendEvent(modal, ftx::Event::Character(key)));
        SendEvent(modal, ftx::Event::Custom);   // the host's frame wake-ups: not keys
    }
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // the sentence's end
    CHECK(replies.sent.empty());
    CHECK(RenderFrame(modal).find("-> ") == std::string::npos);   // nothing picked
    CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));        // deliberate: resumes
    // Picks "two": a lone single-pick question sends at once.
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"two"}));
}

TEST_CASE("ask modal: a question skipped with Tab stays unanswered, not row 0",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"}),
                               Q("Scope", "which scope?", {"small", "large"})},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Tab));      // skip question 1
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // pick "small" -> review
    const auto review = RenderFrame(modal);
    CHECK(review.find("(not answered)") != std::string::npos);
    CHECK(review.find("-> small") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    CHECK(replies.slot(0).at("selected").empty());
    CHECK(replies.slot(1).at("selected") == nlohmann::json::array({"small"}));
}

// --- free text -----------------------------------------------------------------

TEST_CASE("ask modal: Tab on a lone single-pick question reviews instead of sending nothing",
          "[ask_view][regression]") {
    // Skipping the only question used to submit an empty answer at once.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    const auto asking = RenderFrame(modal);
    CHECK(asking.find("pick & send") != std::string::npos);
    CHECK(asking.find("stop the turn") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    CHECK(replies.sent.empty());
    CHECK(RenderFrame(modal).find("(not answered)") != std::string::npos);
    // A pick still sends at once.
    Replies picked;
    auto direct = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                               minimal_test::CoreWidgetKit(), picked.sink());
    REQUIRE(SendEvent(direct, ftx::Event::Character("2")));
    REQUIRE(picked.sent.size() == 1);
    CHECK(picked.sent[0].outcome == v1::PROMPT_OUTCOME_ANSWERED);
}

TEST_CASE("ask modal: the free-text line exists only while \"Type your own answer\" is "
          "picked, and Enter there submits it",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    // The placeholder ("your answer", no "own") is distinct from the row label.
    // Matched from its second glyph: the caret paints the first.
    CHECK(RenderFrame(modal).find("our answer") == std::string::npos);

    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));
    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // highlight "Type your own answer"
    REQUIRE(SendEvent(modal, ftx::Event::Return));      // pick it: focus moves into the line
    CHECK(RenderFrame(modal).find("our answer") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));      // empty: not an answer, stays
    CHECK(replies.sent.empty());
    REQUIRE(SendEvent(modal, ftx::Event::Character("h")));
    REQUIRE(SendEvent(modal, ftx::Event::Character("i")));
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("other") == "hi");
    CHECK(replies.slot(0).at("selected").empty());
}

TEST_CASE("ask modal: Escape in the free-text line returns to the list; a real pick then "
          "clears the typed answer",
          "[ask_view]") {
    // Regression: Escape anywhere used to dismiss the whole ask, so leaving
    // the text line threw every answer away.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // "Type your own answer"
    REQUIRE(SendEvent(modal, ftx::Event::Character("h")));
    REQUIRE(SendEvent(modal, ftx::Event::Escape));           // back to the list
    CHECK(replies.sent.empty());
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));          // highlight "two"
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // pick it -> submit
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"two"}));
    CHECK(replies.slot(0).at("other") == "");
}

TEST_CASE("ask modal: checking \"other\" clears real checkbox picks", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Zones", "which zones?", {"zone A", "zone B"}, true)}, "",
                              theme, minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));   // zone A
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // "other": clears zone A
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // empty text: into the line
    REQUIRE(SendEvent(modal, ftx::Event::Character("x")));
    REQUIRE(SendEvent(modal, ftx::Event::Return));           // -> review (multi-select)
    const auto review = RenderFrame(modal);
    CHECK(review.find("your answer: x") != std::string::npos);
    CHECK(review.find("zone A") == std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    CHECK(replies.slot(0).at("other") == "x");
    CHECK(replies.slot(0).at("selected").empty());
}

TEST_CASE("ask modal: allow_other=false offers no free-text row", "[ask_view]") {
    const auto theme = TestTheme();
    auto q = Q("Approach", "which approach?", {"one", "two"});
    q.allow_other = false;
    Replies replies;
    auto modal = MakeAskModal({q}, "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    CHECK(RenderFrame(modal).find("Type your own answer") == std::string::npos);
}

// --- review and dismissal ----------------------------------------------------

TEST_CASE("ask modal: review freezes the picks; Escape peels one level", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Approach", "which approach?", {"one", "two"}),
                               Q("Scope", "how much scope?", {"small", "large"})},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "two", on to question 2
    REQUIRE(SendEvent(modal, ftx::Event::Tab));              // skip question 2 -> review
    const auto review = RenderFrame(modal);
    CHECK(review.find("-> two") != std::string::npos);
    CHECK(review.find("(not answered)") != std::string::npos);
    CHECK(review.find("enter: submit") != std::string::npos);
    CHECK(review.find("small") == std::string::npos);   // widgets frozen away

    CHECK(SendEvent(modal, ftx::Event::ArrowDown));         // frozen: consumed
    CHECK(SendEvent(modal, ftx::Event::Character("1")));    // frozen: consumed
    CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));       // the host's turn-cancel
    REQUIRE(SendEvent(modal, ftx::Event::Escape));          // -> editing
    CHECK(replies.sent.empty());
    CHECK(RenderFrame(modal).find("pick & next") != std::string::npos);
}

TEST_CASE("ask modal: Escape dismisses at once when nothing is answered, and needs a "
          "second press once something is",
          "[ask_view]") {
    const auto theme = TestTheme();
    SECTION("nothing answered") {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"})}, "", theme, minimal_test::CoreWidgetKit(),
                                  replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_DISMISSED);
    }
    SECTION("an answer entered") {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"})}, "", theme, minimal_test::CoreWidgetKit(),
                                  replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
        REQUIRE(SendEvent(modal, ftx::Event::Escape));   // armed
        CHECK(replies.sent.empty());
        CHECK(RenderFrame(modal).find("esc again") != std::string::npos);
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // any other key disarms
        REQUIRE(SendEvent(modal, ftx::Event::Escape));      // armed again
        CHECK(replies.sent.empty());
        REQUIRE(SendEvent(modal, ftx::Event::Escape));      // dismissed
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_DISMISSED);
    }
}

TEST_CASE("ask modal: moving the highlight is not an answer -- Escape still dismisses at once",
          "[ask_view]") {
    // FTXUI fires the radiobox's on_change for every highlight move, not just
    // for a pick; counted as a touch, one arrow key turned the next Escape
    // into "esc again: discard your answers" with nothing answered.
    const auto theme = TestTheme();
    for (const auto& key : {ftx::Event::ArrowDown, ftx::Event::ArrowUp}) {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"red", "green", "blue"})}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink());
        RenderFrame(modal);
        SendEvent(modal, key);
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_DISMISSED);
    }
}

TEST_CASE("ask modal: an Escape dismissal asks the host to stop the turn; an answer never does",
          "[ask_view]") {
    const auto theme = TestTheme();
    {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.sent[0].stop_turn);
    }
    {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_ANSWERED);
        CHECK_FALSE(replies.sent[0].stop_turn);
    }
}

TEST_CASE("ask modal: the detached free-text slot draws nothing", "[ask_view]") {
    // An empty FTXUI container renders as the literal text "Empty container".
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    CHECK(RenderFrame(modal).find("Empty container") == std::string::npos);
}

// --- the renderer's payload contract -----------------------------------------

TEST_CASE("ask prompt renderer: a payload that is not an ask request throws", "[ask_view]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskPromptRenderer renderer(&minimal_test::CoreWidgetKit());
    CHECK(renderer.kind() == "ask");
    const auto make = [&](const nlohmann::json& payload) {
        return renderer.Make(plugins::PromptView{.kind = "ask", .payload = payload, .asker = ""},
                             theme, [](plugins::PromptReply) {});
    };
    CHECK_THROWS(make(nullptr));
    CHECK_THROWS(make(nlohmann::json{{"questions", nlohmann::json::array()}}));
    CHECK_THROWS(make(nlohmann::json::parse(R"({"questions":[{"question":"q","options":[]}]})")));
    CHECK_THROWS(make(nlohmann::json::parse(
        R"({"questions":[{"question":"q","multiple":"yes","options":[{"label":"a"}]}]})")));
    CHECK(make(nlohmann::json::parse(
              R"({"questions":[{"question":"q","header":"h","multiple":false,
                  "allow_other":true,"options":[{"label":"a","description":""}]}]})")) !=
          nullptr);
}

// --- another member's question -------------------------------------------------

TEST_CASE("ask modal: another member's question is marked under the title; the shown one's is not",
          "[ask_view][unit]") {
    const auto theme = TestTheme();
    plugins::PromptOrigin origin;
    origin.session_id = "s-child";
    origin.path = {{"s-root", "auth-refactor"}, {"s-child", "find callers"}};
    origin.elsewhere = true;
    Replies replies;
    auto marked = MakeAskModal({Q("A", "which one?", {"one", "two"})}, "research", theme,
                               minimal_test::CoreWidgetKit(), replies.sink(), {}, origin);
    const auto frame = RenderFrame(marked, 80, 30);
    INFO(frame);
    CHECK(frame.find("research asks") != std::string::npos);
    CHECK(frame.find("⤷ from research › \"find callers\"") != std::string::npos);
    CHECK(frame.find("in auth-refactor › find callers") != std::string::npos);
    CHECK(minimal::testing::ScreenLineOf(frame, "⤷ from") < minimal::testing::ScreenLineOf(frame, "which one?"));

    origin.elsewhere = false;
    auto own = MakeAskModal({Q("A", "which one?", {"one", "two"})}, "research", theme,
                            minimal_test::CoreWidgetKit(), replies.sink(), {}, origin);
    CHECK(RenderFrame(own, 80, 30).find("⤷") == std::string::npos);
    CHECK(minimal::ask_view::OriginLine("", plugins::PromptOrigin{.session_id = "s",
                                                                  .path = {},
                                                                  .elsewhere = true}) ==
          "⤷ from another session");
}

// --- the cursor ------------------------------------------------------------------

namespace {

// The frame's line carrying `needle`, escape codes and all.
std::string LineOf(const std::string& frame, const std::string& needle) {
    const auto at = frame.find(needle);
    if (at == std::string::npos) return {};
    const auto begin = frame.rfind('\n', at);
    const auto end = frame.find('\n', at);
    return frame.substr(begin == std::string::npos ? 0 : begin + 1,
                        end == std::string::npos ? std::string::npos
                                                 : end - (begin == std::string::npos ? 0 : begin + 1));
}

// The cursor row is the one option label drawn bold.
bool Cursor(const std::string& frame, const std::string& label) {
    return LineOf(frame, label).find("\x1B[1m") != std::string::npos;
}

int CursorCount(const std::string& frame, const std::vector<std::string>& labels) {
    int n = 0;
    for (const auto& label : labels) n += Cursor(frame, label) ? 1 : 0;
    return n;
}

ftx::Event Pointer(ftx::Mouse::Button button, ftx::Mouse::Motion motion, int x, int y) {
    ftx::Mouse mouse;
    mouse.button = button;
    mouse.motion = motion;
    mouse.x = x;
    mouse.y = y;
    return ftx::Event::Mouse("", mouse);
}

}  // namespace

TEST_CASE("ask modal: exactly one cursor, in the focused question -- untouched or not",
          "[ask_view]") {
    // Regression: a list kept its highlighted row after focus left it (two
    // bars on screen), and an untouched single-pick question drew no cursor
    // at all, so the keys acted on a row nobody could see.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "colour?", {"red", "green", "blue"}),
                               Q("B", "size?", {"small", "large"}),
                               Q("C", "zones?", {"zA", "zB"}, /*multiple=*/true)},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    const std::vector<std::string> labels = {"1. red", "2. green", "3. blue", "1. small",
                                             "2. large", "1. zA", "2. zB"};
    auto frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "1. red"));
    CHECK(CursorCount(frame, labels) == 1);
    // The clamp's row 0 is the cursor, not a pick.
    CHECK(frame.find("◉") == std::string::npos);

    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // pick green, on to B
    frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "1. small"));
    CHECK(CursorCount(frame, labels) == 1);
    CHECK(LineOf(frame, "2. green").find("◉") != std::string::npos);

    REQUIRE(SendEvent(modal, ftx::Event::Tab));   // on to the checkboxes
    frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "1. zA"));
    CHECK(CursorCount(frame, labels) == 1);

    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // toggle zB: the cursor follows
    frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "2. zB"));
    CHECK(CursorCount(frame, labels) == 1);
}

TEST_CASE("ask modal: a passing pointer neither lights a row nor takes the keys",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "colour?", {"red", "green"}),
                               Q("B", "size?", {"small", "large"})},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    auto frame = RenderFrame(modal, 80, 40);
    const int y = ScreenLineOf(frame, "2. large");
    REQUIRE(y >= 0);
    SendEvent(modal, Pointer(ftx::Mouse::None, ftx::Mouse::Moved, 10, y));
    frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "1. red"));
    CHECK(CursorCount(frame, {"1. red", "2. green", "1. small", "2. large"}) == 1);
    // The keys are still question A's.
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    CHECK(Cursor(RenderFrame(modal, 80, 40), "1. small"));
}

TEST_CASE("ask modal: a click moves the cursor with the pick, so Enter keeps it",
          "[ask_view]") {
    // Regression: FTXUI's click moved the pick but not the row the keys act
    // on -- two bars, and the next Enter re-picked the row the cursor had
    // been on before the click.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "colour?", {"red", "green", "blue"}),
                               Q("B", "size?", {"small", "large"})},
                              "", theme, minimal_test::CoreWidgetKit(), replies.sink());
    auto frame = RenderFrame(modal, 80, 40);
    const int y = ScreenLineOf(frame, "3. blue");
    REQUIRE(y >= 0);
    REQUIRE(SendEvent(modal, Pointer(ftx::Mouse::Left, ftx::Mouse::Pressed, 10, y)));
    frame = RenderFrame(modal, 80, 40);
    CHECK(Cursor(frame, "3. blue"));
    CHECK(CursorCount(frame, {"1. red", "2. green", "3. blue", "1. small", "2. large"}) == 1);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // keeps blue, on to B
    REQUIRE(SendEvent(modal, ftx::Event::Tab));      // B skipped -> review
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // submit
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"blue"}));
}

// --- the multi-line free-text answer ------------------------------------------

namespace {

const ftx::Event kPasteStart = ftx::Event::Special("\x1b[200~");
const ftx::Event kPasteEnd = ftx::Event::Special("\x1b[201~");

// A bracketed paste as FTXUI delivers it: the start marker, one event per
// character -- a line break a plain Return, a tab a Tab -- and the end marker.
void Paste(const ftx::Component& modal, const std::string& text) {
    REQUIRE(SendEvent(modal, kPasteStart));
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t start = i;
        (void)minimal::common::Utf8Decode(text, i);
        const std::string glyph = text.substr(start, i - start);
        if (glyph == "\n") {
            SendEvent(modal, ftx::Event::Return);
        } else if (glyph == "\t") {
            SendEvent(modal, ftx::Event::Tab);
        } else {
            SendEvent(modal, ftx::Event::Character(glyph));
        }
    }
    REQUIRE(SendEvent(modal, kPasteEnd));
}

void Type(const ftx::Component& modal, const std::string& text) {
    for (const char c : text) REQUIRE(SendEvent(modal, ftx::Event::Character(std::string(1, c))));
}

minimal::ask_view::AskKeys AltEnterNewline() {
    return {ParseKeySpec("alt+enter"), "alt+enter"};
}

const std::string kPastedJson =
    "{\n\t\"name\": \"multi line\",\n  \"items\": [1, 2, 3],\n  \"note\": \"é ✓\"\n}\n";

}  // namespace

TEST_CASE("ask modal: a bracketed paste of multi-line JSON arrives intact; Enter then sends",
          "[ask_view]") {
    // Regression: each pasted line break arrived as a plain Return, which
    // advanced past the question -- the answer was the first line, and the
    // rest of the paste fell on the next question or the review.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Config", "paste the config", {"default"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "Type your own answer"
    Paste(modal, kPastedJson);
    CHECK(replies.sent.empty());   // no pasted line break sent it
    REQUIRE(SendEvent(modal, ftx::Event::Return));            // Enter still confirms
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_ANSWERED);
    CHECK(replies.slot(0).at("other") == kPastedJson);
    CHECK(replies.slot(0).at("selected").empty());
    // What the host puts on the wire (tab_ui.cpp: the reply's dump) carries
    // the text byte for byte.
    const auto wire = nlohmann::json::parse(
        replies.sent[0].answer.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    CHECK(wire.at("answers").at(0).at("other").get<std::string>() == kPastedJson);
}

TEST_CASE("ask modal: Enter in the text line moves on to the next question, the paste kept",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal(
        {Q("Config", "paste the config", {"default"}), Q("Scope", "how much?", {"small", "large"})},
        "", theme, minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    Paste(modal, "a\nb");
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // -> question 2
    CHECK(replies.sent.empty());
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // small -> review
    REQUIRE(SendEvent(modal, ftx::Event::Return));            // submit
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("other") == "a\nb");
    CHECK(replies.slot(1).at("selected") == nlohmann::json::array({"small"}));
}

TEST_CASE("ask modal: the prompt's newline key inserts a line break in the text line",
          "[ask_view]") {
    const auto theme = TestTheme();
    for (const auto& newline : ParseKeySpec("alt+enter")) {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
        REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
        CHECK(RenderFrame(modal).find("alt+enter: new line") != std::string::npos);
        Type(modal, "ab");
        REQUIRE(SendEvent(modal, ftx::Event::ArrowLeft));   // caret between a and b
        REQUIRE(SendEvent(modal, newline));
        CHECK(replies.sent.empty());
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.slot(0).at("other") == "a\nb");
    }
}

TEST_CASE("ask modal: a blank typed answer is no answer", "[ask_view][regression]") {
    // Review: only line breaks and spaces (the newline key, a paste) counted
    // as an answer and reached the model as a blank quoted one.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    Paste(modal, "  \n\t\n ");
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // stays: nothing said
    CHECK(replies.sent.empty());
    Type(modal, "x");
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("other").get<std::string>().find('x') != std::string::npos);
}

TEST_CASE("ask modal: without a newline binding the key types nothing and no hint names it",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    CHECK(RenderFrame(modal).find("new line") == std::string::npos);
    Type(modal, "a");
    SendEvent(modal, ftx::Event::Special("\x1b[13;2u"));
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("other") == "a");
}

TEST_CASE("ask modal: a paste with no text line focused picks, advances and submits nothing",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"}), Q("B", "q2?", {"x", "y"})}, "",
                              theme, minimal_test::CoreWidgetKit(), replies.sink());
    Paste(modal, "2\n1\n\n");
    CHECK(replies.sent.empty());
    CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
    // ...and in the review, a pasted line break is not the submitting Enter.
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    REQUIRE(SendEvent(modal, ftx::Event::Tab));   // past the last: review
    REQUIRE(RenderFrame(modal).find("review answers") != std::string::npos);
    Paste(modal, "a\nb\n");
    CHECK(replies.sent.empty());
}

TEST_CASE("ask modal: a long answer wraps and its field stops growing at the cap", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));

    SECTION("one long line wraps instead of running off the edge") {
        Paste(modal, std::string(150, 'x') + " WRAPEND");
        const auto frame = RenderFrame(modal, 60, 40);
        CHECK(frame.find("WRAPEND") != std::string::npos);
    }
    SECTION("forty lines show a window of kAnswerMaxRows, the caret's end in it") {
        std::string text;
        for (int k = 0; k < 40; ++k) {
            text += "row" + std::to_string(100 + k) + (k + 1 < 40 ? "\n" : "");
        }
        Paste(modal, text);
        const auto frame = RenderFrame(modal, 80, 60);
        int shown = 0;
        for (int k = 0; k < 40; ++k) {
            if (frame.find("row" + std::to_string(100 + k)) != std::string::npos) ++shown;
        }
        CHECK(shown == static_cast<int>(minimal::ask_view::kAnswerMaxRows));
        CHECK(frame.find("row139") != std::string::npos);   // the caret's row
        CHECK(frame.find("row100") == std::string::npos);
        CHECK(frame.find("↑") != std::string::npos);        // rows hide above
        CHECK(frame.find("enter: send") != std::string::npos);   // the hints still fit
        // The answer itself is never cut to the window.
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.slot(0).at("other") == text);
    }
}

TEST_CASE("ask modal: the field's window keeps its place across frames over wrapped rows",
          "[ask_view]") {
    // Regression: every frame's first layout pass (at the unwrapped width)
    // persisted its window, so the real pass started from the wrong top and
    // an ArrowUp hid the rows below the caret.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    std::string text;
    for (int k = 0; k < 10; ++k) {
        text += "L" + std::to_string(k) + std::string(140, 'x') + "END" + std::to_string(k) +
                (k + 1 < 10 ? "\n" : "");
    }
    Paste(modal, text);
    CHECK(RenderFrame(modal, 60, 40).find("END9") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // the caret to line 8, still in view
    const auto frame = RenderFrame(modal, 60, 40);
    CHECK(frame.find("END8") != std::string::npos);
    CHECK(frame.find("END9") != std::string::npos);   // the window did not move
}

TEST_CASE("ask modal: Esc ends a paste whose end marker never came; Ctrl+C passes through",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, kPasteStart));
    CHECK(RenderFrame(modal).find("esc: stop pasting") != std::string::npos);
    CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));   // the host's turn-cancel
    REQUIRE(SendEvent(modal, kPasteStart));
    REQUIRE(SendEvent(modal, ftx::Event::Escape));       // ends the paste, dismisses nothing
    CHECK(replies.sent.empty());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // a key again: picks and sends
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"two"}));
}

TEST_CASE("ask modal: mid-paste a character the newline key is bound to stays text",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink(), {ParseKeySpec("n"), "n"});
    REQUIRE_FALSE(ParseKeySpec("n").empty());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    Paste(modal, "an");
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("other") == "an");
}

TEST_CASE("ask modal: the review shows a multi-line answer's first lines and the rest's count",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    Paste(modal, "L1\n  L2\nL3\nL4\nL5\nL6");
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // -> B
    REQUIRE(SendEvent(modal, ftx::Event::Tab));      // -> review
    const auto review = RenderFrame(modal, 80, 40);
    CHECK(review.find("-> your answer:") != std::string::npos);
    CHECK(review.find("     L2") != std::string::npos);   // indentation kept
    CHECK(review.find("L4") != std::string::npos);
    CHECK(review.find("L5") == std::string::npos);
    CHECK(review.find("(+2 more lines)") != std::string::npos);
}

TEST_CASE("answer field layout: word wrap, caret rows, and a window that follows the caret",
          "[ask_view]") {
    using minimal::ask_view::AnswerWindow;
    using minimal::ask_view::LayoutAnswer;
    const std::string text = "hello world\nfoo";
    // "hello " fits a 7-column row; "world" wraps whole.
    const auto layout = LayoutAnswer(text, 6, 7);
    REQUIRE(layout.rows.size() == 3);
    CHECK(text.substr(layout.rows[0].begin, layout.rows[0].end - layout.rows[0].begin) ==
          "hello ");
    CHECK(text.substr(layout.rows[1].begin, layout.rows[1].end - layout.rows[1].begin) ==
          "world");
    // At the wrap point the caret starts the later row...
    CHECK(layout.cursor_row == 1);
    CHECK(layout.cursor_col == 0);
    // ...at a line's end it stays on that line.
    const auto at_end = LayoutAnswer(text, 11, 7);
    CHECK(at_end.cursor_row == 1);
    CHECK(at_end.cursor_col == 5);
    // A word wider than the row breaks at the limit.
    CHECK(LayoutAnswer("abcdefghij", 0, 4).rows.size() == 3);
    // A space a hard break left at a row's start is no break point: no row
    // of nothing but a space.
    const std::string spaced = "abcd efgh";
    for (const auto& row : LayoutAnswer(spaced, 0, 4).rows) {
        CHECK(spaced.substr(row.begin, row.end - row.begin) != " ");
    }
    // An empty answer and an empty last line are rows too.
    CHECK(LayoutAnswer("", 0, 10).rows.size() == 1);
    const auto trailing = LayoutAnswer("a\n", 2, 10);
    CHECK(trailing.rows.size() == 2);
    CHECK(trailing.cursor_row == 1);

    // The window moves only as far as the caret needs.
    minimal::ask_view::AnswerLayout tall;
    tall.rows.resize(20);
    tall.cursor_row = 19;
    CHECK(AnswerWindow(tall, 0, 8) == 12);
    tall.cursor_row = 13;
    CHECK(AnswerWindow(tall, 12, 8) == 12);
    tall.cursor_row = 5;
    CHECK(AnswerWindow(tall, 12, 8) == 5);
    tall.rows.resize(6);   // the text shrank: no window past its end
    tall.cursor_row = 5;
    CHECK(AnswerWindow(tall, 5, 8) == 0);
}

TEST_CASE("ask prompt renderer: the newline key is the keymap's prompt.newline", "[ask_view]") {
    class KeymapUi final : public plugins::HostUi {
    public:
        explicit KeymapUi(std::string key) : key_(std::move(key)) {}
        void RequestRedraw() override {}
        void ShowView(const std::string&) override {}
        void CloseView(const std::string&) override {}
        void SetPanelVisible(const std::string&, bool) override {}
        void FocusPanel(const std::string&) override {}
        std::vector<plugins::KeyBindingInfo> KeyBindings() const override {
            return {{.id = "turn.cancel", .key = "escape"}, {.id = "prompt.newline", .key = key_}};
        }
        std::vector<CommandCatalogEntry> CommandCatalog() const override { return {}; }
        std::vector<std::string> ThemeNames() const override { return {}; }

    private:
        std::string key_;
    };
    const KeymapUi shift("shift+enter");
    const auto keys = minimal::ask_view::ResolveAskKeys(&shift);
    CHECK(keys.newline == ParseKeySpec("shift+enter"));
    CHECK(keys.newline_name == "shift+enter");
    const KeymapUi unbound("");
    CHECK(minimal::ask_view::ResolveAskKeys(&unbound).newline.empty());
    CHECK(minimal::ask_view::ResolveAskKeys(nullptr).newline.empty());
}

// --- review-fix regressions --------------------------------------------------

TEST_CASE("ask modal: Tab past a lone single-pick question already picked reviews, not sends",
          "[ask_view][regression]") {
    // The README's Tab: "past the last (even a lone question's) the review
    // list". A pick made with Space, then Tab, used to send at once.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));   // pick "one", stay
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    CHECK(replies.sent.empty());
    const auto review = RenderFrame(modal);
    CHECK(review.find("review answers") != std::string::npos);
    CHECK(review.find("-> one") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"one"}));
}

TEST_CASE("ask modal: a typed answer stops at its size bound", "[ask_view][regression]") {
    // Unbounded, a large paste grew the buffer every frame lays out, and a
    // reply over the server's bound read as a dismissal.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Config", "paste it", {"default"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "Type your own answer"
    Paste(modal, std::string(minimal::ask_view::kAnswerMaxBytes - 1, 'x') + "\nyz");
    Type(modal, "more");
    CHECK(RenderFrame(modal).find("the answer is full") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    const auto other = replies.slot(0).at("other").get<std::string>();
    CHECK(other.size() == minimal::ask_view::kAnswerMaxBytes);
    CHECK(other.back() == '\n');   // the line break fit; nothing after it did
}

TEST_CASE("ask prompt renderer: a question without text, or blank or repeated labels, throws",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskPromptRenderer renderer(&minimal_test::CoreWidgetKit());
    const auto make = [&](const char* payload) {
        return renderer.Make(plugins::PromptView{.kind = "ask",
                                                 .payload = nlohmann::json::parse(payload),
                                                 .asker = ""},
                             theme, [](plugins::PromptReply) {});
    };
    CHECK_THROWS(make(R"({"questions":[{"options":[{"label":"a"}]}]})"));
    CHECK_THROWS(make(R"({"questions":[{"question":"","options":[{"label":"a"}]}]})"));
    CHECK_THROWS(make(R"({"questions":[{"question":"q","options":[{"label":""}]}]})"));
    CHECK_THROWS(make(R"({"questions":[{"question":"q","options":[{"label":"a"},{"label":"a"}]}]})"));
}

TEST_CASE("ask modal: a tall question opens on its title, not centred on the first row",
          "[ask_view][regression]") {
    // FTXUI's Checkbox tags its rows `focus`, and the focused widget's tag
    // outranked the title's: the frame opened centred on the first row.
    const auto theme = TestTheme();
    Replies replies;
    std::string tall = "context";
    for (int k = 0; k < 20; ++k) tall += "\nline " + std::to_string(k);
    auto modal = MakeAskModal({Q("Pick", tall, {"one", "two"}, /*multiple=*/true)}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    CHECK(RenderFrame(modal, 80, 16).find("the assistant asks") != std::string::npos);
}

TEST_CASE("ask modal: stray text on the review does not mute the keys back in editing",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    REQUIRE(SendEvent(modal, ftx::Event::Tab));                 // -> review
    REQUIRE(SendEvent(modal, ftx::Event::Character("q")));      // stray, swallowed
    REQUIRE(SendEvent(modal, ftx::Event::Escape));              // -> editing
    CHECK(RenderFrame(modal).find("typing went here") == std::string::npos);
}

TEST_CASE("ask modal: stray text takes back an armed dismissal, as its hint says",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
    REQUIRE(SendEvent(modal, ftx::Event::Escape));              // armed
    REQUIRE(SendEvent(modal, ftx::Event::Character("w")));      // "any other key: keep editing"
    REQUIRE(SendEvent(modal, ftx::Event::Escape));              // armed again, not dismissed
    CHECK(replies.sent.empty());
}

TEST_CASE("ask modal: a pointer passing over a tall question leaves it on its title",
          "[ask_view][regression]") {
    // Every mouse event counted as an interaction: a hover handed the
    // viewport to the widgets' anchors before any key or click.
    const auto theme = TestTheme();
    Replies replies;
    std::string tall = "context";
    for (int k = 0; k < 20; ++k) tall += "\nline " + std::to_string(k);
    auto modal = MakeAskModal({Q("Pick", tall, {"one", "two"}, /*multiple=*/true)}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    ftx::Mouse hover;
    hover.button = ftx::Mouse::None;
    hover.motion = ftx::Mouse::Moved;
    hover.x = 10;
    hover.y = 10;
    SendEvent(modal, ftx::Event::Mouse("", hover));
    CHECK(RenderFrame(modal, 80, 16).find("the assistant asks") != std::string::npos);
}

TEST_CASE("ask modal: Tab on the text line skips ahead like the list, the text kept",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"})}, "", theme, minimal_test::CoreWidgetKit(),
                              replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "Type your own answer"
    Type(modal, "abc");
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    CHECK(replies.sent.empty());
    const auto review = RenderFrame(modal);
    CHECK(review.find("review answers") != std::string::npos);
    CHECK(review.find("your answer: abc") != std::string::npos);
}

TEST_CASE("ask modal: picking \"Type your own answer\" by space or click moves into its line",
          "[ask_view][regression]") {
    // Review: only Enter and a digit moved the keys there; space and a click
    // left them on the list, which swallowed the answer as stray typing.
    const auto theme = TestTheme();
    SECTION("space on a single pick") {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one", "two"})}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));
        REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));
        Type(modal, "hi");
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(replies.sent.size() == 1);
        CHECK(replies.slot(0).at("other") == "hi");
    }
    SECTION("space on a checkbox list") {
        Replies replies;
        auto modal = MakeAskModal({Q("A", "q?", {"one"}, true)}, "", theme,
                                  minimal_test::CoreWidgetKit(), replies.sink());
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));
        REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));
        Type(modal, "hi");
        REQUIRE(SendEvent(modal, ftx::Event::Return));   // -> review
        CHECK(RenderFrame(modal).find("your answer: hi") != std::string::npos);
    }
}

TEST_CASE("ask modal: text left in an unticked \"Type your own answer\" is no answer to "
          "Escape",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}, true)}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // tick "other": into its line
    Type(modal, "abc");
    REQUIRE(SendEvent(modal, ftx::Event::Escape));           // back to the list
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // untick it: nothing answered
    REQUIRE(SendEvent(modal, ftx::Event::Escape));           // dismissed at once
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.sent[0].outcome == v1::PROMPT_OUTCOME_DISMISSED);
}

TEST_CASE("ask modal: the hints say what Enter and the digits do where the keys are",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}), Q("B", "q2?", {"x"}, true)}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    CHECK(RenderFrame(modal, 120).find("enter/1-9: pick & next") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "other": into its line
    // Blank, Enter stays put: the hint does not offer it.
    auto frame = RenderFrame(modal, 120);
    CHECK(frame.find("enter: next") == std::string::npos);
    CHECK(frame.find("tab: skip") != std::string::npos);
    Type(modal, "a");
    CHECK(RenderFrame(modal, 120).find("enter: next") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));            // -> the checkbox question
    CHECK(RenderFrame(modal, 120).find("space/1-9: toggle") != std::string::npos);
}

TEST_CASE("ask modal: ArrowUp past a list's first row goes back to the earlier question",
          "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one", "two"}), Q("B", "q2?", {"x"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Tab));       // skip question 1
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // back into question 1
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));   // "two", on to question 2
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // "x" -> review
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    CHECK(replies.slot(0).at("selected") == nlohmann::json::array({"two"}));
    CHECK(replies.slot(1).at("selected") == nlohmann::json::array({"x"}));
}

TEST_CASE("ask modal: the review names each question, not only its number",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("", "which approach?", {"one"}), Q("", "how much?", {"x"})}, "",
                              theme, minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    REQUIRE(SendEvent(modal, ftx::Event::Tab));   // -> review
    const auto review = RenderFrame(modal, 100, 30);
    CHECK(review.find("1/2  which approach?") != std::string::npos);
    CHECK(review.find("2/2  how much?") != std::string::npos);
}

TEST_CASE("ask modal: the review's hint says when a paste is under way", "[ask_view]") {
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("A", "q?", {"one"}, true)}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink());
    REQUIRE(SendEvent(modal, ftx::Event::Tab));   // -> review
    REQUIRE(SendEvent(modal, kPasteStart));
    CHECK(RenderFrame(modal).find("esc: stop pasting") != std::string::npos);
}

TEST_CASE("ask modal: the newline key fits where one byte of room is left",
          "[ask_view][regression]") {
    // Review: the byte guard measured alt+enter's two bytes, not the one it inserts.
    const auto theme = TestTheme();
    Replies replies;
    auto modal = MakeAskModal({Q("Config", "paste it", {"default"})}, "", theme,
                              minimal_test::CoreWidgetKit(), replies.sink(), AltEnterNewline());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    Paste(modal, std::string(minimal::ask_view::kAnswerMaxBytes - 1, 'x'));
    REQUIRE(SendEvent(modal, ParseKeySpec("alt+enter").front()));
    Type(modal, "y");   // full now: dropped
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(replies.sent.size() == 1);
    const auto other = replies.slot(0).at("other").get<std::string>();
    CHECK(other.size() == minimal::ask_view::kAnswerMaxBytes);
    CHECK(other.back() == '\n');
}

TEST_CASE("answer field layout: an overflowing space breaks the row; a combining mark stays "
          "with its glyph",
          "[ask_view][regression]") {
    using minimal::ask_view::LayoutAnswer;
    const std::string spaced = "abcd efgh";
    const auto layout = LayoutAnswer(spaced, 0, 4);
    REQUIRE(layout.rows.size() == 2);
    CHECK(spaced.substr(layout.rows[1].begin, layout.rows[1].end - layout.rows[1].begin) ==
          "efgh");
    // A wide glyph in a one-column field, then a combining acute accent.
    const std::string combined = "\xE4\xB8\xAD\xCC\x81";
    CHECK(LayoutAnswer(combined, 0, 1).rows.size() == 1);
}

// --- the transcript row --------------------------------------------------------

namespace {

nlohmann::json AskDisplay(const std::string& outcome, const std::string& other = {}) {
    return nlohmann::json{
        {"kind", "ask"},
        {"outcome", outcome},
        {"questions",
         nlohmann::json::array({nlohmann::json{{"header", "Approach"},
                                               {"question", "which approach?"},
                                               {"selected", other.empty()
                                                                ? nlohmann::json::array({"one"})
                                                                : nlohmann::json::array()},
                                               {"other", other}}})}};
}

}  // namespace

TEST_CASE("ask display: the row records each question and its answer", "[ask_view]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    CHECK(renderer.collapsed_by_default() == false);

    const nlohmann::json input = nlohmann::json::object();
    const auto display = AskDisplay("answered");
    const plugins::ToolResultView view{.tool_name = "ask",
                                       .tool_input = input,
                                       .display = display,
                                       .result_text = "1. Approach: the user selected: one"};
    const auto expanded = RenderElement(renderer.Render(view, theme, {}));
    CHECK(expanded.find("ask") != std::string::npos);   // the (aliased) tool name
    CHECK(expanded.find("Approach: which approach?") != std::string::npos);
    CHECK(expanded.find("-> one") != std::string::npos);

    plugins::RowRenderContext collapsed;
    collapsed.collapsed = true;
    const auto line = RenderElement(renderer.Render(view, theme, collapsed));
    CHECK(line.find("which approach?  -> one") != std::string::npos);

    const auto dismissed_display = AskDisplay("timed_out");
    const plugins::ToolResultView dismissed{.tool_name = "ask_user",
                                            .tool_input = input,
                                            .display = dismissed_display,
                                            .result_text = "..."};
    CHECK(RenderElement(renderer.Render(dismissed, theme, {})).find("unattended timeout") !=
          std::string::npos);
}

TEST_CASE("ask display: a multi-line typed answer keeps its lines, and one line when collapsed",
          "[ask_view]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    const auto display = AskDisplay("answered", "{\n\t\"a\": 1\n}");
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    const auto expanded = RenderElement(renderer.Render(view, theme, {}));
    CHECK(expanded.find("-> your answer: {") != std::string::npos);
    CHECK(expanded.find("         \"a\": 1") != std::string::npos);   // the tab, expanded
    CHECK(ScreenLineOf(expanded, "}") > ScreenLineOf(expanded, "\"a\": 1"));

    plugins::RowRenderContext collapsed;
    collapsed.collapsed = true;
    const auto line = RenderElement(renderer.Render(view, theme, collapsed));
    CHECK(line.find("-> your answer: { …") != std::string::npos);
}

TEST_CASE("ask display: a long answer typed on one line is cut, not wrapped whole",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    std::string answer;
    for (int k = 0; k < 2000; ++k) answer += "word ";
    const auto display = AskDisplay("answered", answer);
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    const auto expanded = RenderElement(renderer.Render(view, theme, {}), 80, 400);
    int rows = 0;
    for (std::size_t at = expanded.find("word"); at != std::string::npos;) {
        ++rows;
        const std::size_t end = expanded.find('\n', at);
        if (end == std::string::npos) break;
        at = expanded.find("word", end);
    }
    CHECK(rows < 40);   // ~2 KiB at 80 columns, not the whole 10 KB
    CHECK(expanded.find("…") != std::string::npos);
}

TEST_CASE("ask display: a long typed answer shows its first lines and how many follow",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    std::string answer = "line 0";
    for (int k = 1; k < 100; ++k) answer += "\nline " + std::to_string(k);
    const auto display = AskDisplay("answered", answer);
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    const auto expanded = RenderElement(renderer.Render(view, theme, {}), 80, 200);
    CHECK(expanded.find("line 1") != std::string::npos);
    CHECK(expanded.find("line 99") == std::string::npos);
    CHECK(expanded.find("more lines)") != std::string::npos);
}

TEST_CASE("ask display: the collapsed row stays one line whatever the question holds",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    auto display = AskDisplay("answered");
    display["questions"][0]["question"] = "which\napproach?";
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    plugins::RowRenderContext collapsed;
    collapsed.collapsed = true;
    const auto line = RenderElement(renderer.Render(view, theme, collapsed));
    CHECK(ScreenLineOf(line, "which") == ScreenLineOf(line, "approach?"));
    CHECK(ScreenLineOf(line, "-> one") == ScreenLineOf(line, "which"));
}

TEST_CASE("chat view: an ask row starts expanded by its display kind, whatever the tool "
          "is called",
          "[ask_view]") {
    // Regression: the expanded default was keyed by the literal tool name
    // "ask_user", so an operator alias silently collapsed the row.
    const auto theme = TestTheme();
    plugins::MarkdownEngineRegistry engine_registry;
    minimal::client::markdown_md4c::RegisterEngine(engine_registry, nullptr, nullptr);
    plugins::MessageRendererRegistry messages;
    plugins::ToolResultRendererRegistry tool_renderers;
    plugins::DisplayRendererRegistry display_renderers;
    minimal::client::chat_renderers::RegisterMessageRenderers(messages, *engine_registry.get());
    display_renderers.Register(std::make_unique<minimal::ask_view::AskDisplayRenderer>());

    v1::StoredMessage call;
    call.set_seq(1);
    call.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    auto* use = call.mutable_message()->add_content()->mutable_tool_use();
    use->set_id("call-ask-1");
    use->set_name("ask");   // aliased
    v1::StoredMessage result;
    result.set_seq(2);
    result.mutable_message()->set_role(v1::ROLE_USER);
    auto* tool_result = result.mutable_message()->add_content()->mutable_tool_result();
    tool_result->set_tool_use_id("call-ask-1");
    tool_result->add_content()->mutable_text()->set_text("1. Approach: the user selected: one");
    tool_result->set_display_json(AskDisplay("answered").dump());

    minimal_test::ChatViewHarness view(theme, messages, tool_renderers, display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "session-ask";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{result, call});
    const auto frame = RenderElement(view.Render(snap), 100, 30);
    CHECK(frame.find("Approach: which approach?") != std::string::npos);
    CHECK(frame.find("-> one") != std::string::npos);
}

TEST_CASE("chat view: a display renderer whose collapse opinion throws costs that row's default, "
          "not the pane",
          "[ask_view]") {
    // IsCollapsed called collapsed_by_default() unguarded while every render
    // call around it is contained: one throwing kind took down the whole
    // pane's rebuild for the tab.
    class ThrowingOpinion final : public plugins::DisplayRenderer {
    public:
        std::string_view kind() const override { return "flaky"; }
        std::optional<bool> collapsed_by_default() const override {
            throw std::runtime_error("no opinion");
        }
        ftxui::Element Render(const plugins::ToolResultView&, const minimal::client::Theme&,
                              const plugins::RowRenderContext&) const override {
            return ftxui::text("flaky body");
        }
    };
    const auto theme = TestTheme();
    plugins::MarkdownEngineRegistry engine_registry;
    minimal::client::markdown_md4c::RegisterEngine(engine_registry, nullptr, nullptr);
    plugins::MessageRendererRegistry messages;
    plugins::ToolResultRendererRegistry tool_renderers;
    plugins::DisplayRendererRegistry display_renderers;
    minimal::client::chat_renderers::RegisterMessageRenderers(messages, *engine_registry.get());
    display_renderers.Register(std::make_unique<ThrowingOpinion>());

    v1::StoredMessage call;
    call.set_seq(1);
    call.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    auto* use = call.mutable_message()->add_content()->mutable_tool_use();
    use->set_id("call-1");
    use->set_name("probe");
    v1::StoredMessage result;
    result.set_seq(2);
    result.mutable_message()->set_role(v1::ROLE_USER);
    auto* tool_result = result.mutable_message()->add_content()->mutable_tool_result();
    tool_result->set_tool_use_id("call-1");
    tool_result->add_content()->mutable_text()->set_text("probed");
    tool_result->set_display_json(nlohmann::json{{"kind", "flaky"}}.dump());
    v1::StoredMessage answer;
    answer.set_seq(3);
    answer.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    answer.mutable_message()->add_content()->mutable_text()->set_text("the pane still draws");

    minimal_test::ChatViewHarness view(theme, messages, tool_renderers, display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "session-flaky";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{answer, result, call});
    std::string frame;
    CHECK_NOTHROW(frame = RenderElement(view.Render(snap), 100, 30));
    CHECK(frame.find("the pane still draws") != std::string::npos);
}

TEST_CASE("ask display: a long unbroken answer wraps instead of clipping its tail",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    const std::string answer = std::string(100, 'a') + "TAIL";
    const auto display = AskDisplay("answered", answer);
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    const auto expanded = RenderElement(renderer.Render(view, theme, {}), 60, 10);
    CHECK(expanded.find("TAIL") != std::string::npos);
    // The continuation row lines up under the answer, not the arrow.
    const int row = ScreenLineOf(expanded, "\xE2\x86\xAA");
    REQUIRE(row > 0);
    ftxui::Screen screen(60, 10);
    ftxui::Render(screen, renderer.Render(view, theme, {}));
    CHECK(screen.PixelAt(5, row).character == "\xE2\x86\xAA");
}

TEST_CASE("ask display: the collapsed row keeps the answer beside a long question",
          "[ask_view][regression]") {
    const auto theme = TestTheme();
    minimal::ask_view::AskDisplayRenderer renderer;
    const nlohmann::json input = nlohmann::json::object();
    auto display = AskDisplay("answered");
    display["questions"][0]["question"] = std::string(150, 'q') + "?";
    const plugins::ToolResultView view{
        .tool_name = "ask", .tool_input = input, .display = display, .result_text = "..."};
    plugins::RowRenderContext collapsed;
    collapsed.collapsed = true;
    CHECK(RenderElement(renderer.Render(view, theme, collapsed), 100).find("-> one") !=
          std::string::npos);
}
