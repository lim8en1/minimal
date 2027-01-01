// The bundled consent-prompts plugin: the permission and confirmation modals
// (moved from core's view_factory tests with them), the prompt-kind
// renderers over them, and core's side of the two kinds -- the payloads it
// sends and the fail-closed reading of the answers.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "consent_modals.hpp"
#include "consent_prompts.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "widget_kit_fixture.hpp"

#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/view/tab_ui.hpp"

using namespace minimal::client::consent_prompts;
using namespace minimal_test;
using namespace minimal::testing;
namespace ftx = ftxui;
namespace client = minimal::client;
namespace plugins = minimal::client::plugins;
namespace v1 = minimal::v1;
using Theme = minimal::client::Theme;
using minimal::client::ColorDepth;

namespace {

Theme TestTheme() {
    return Theme::Parse(R"({"name":"test","colors":{}})", ColorDepth::Truecolor);
}

const plugins::WidgetKit& Kit() { return CoreWidgetKit(); }

using std::chrono::milliseconds;

// The typing guard's time, driven by hand: the clock, and the last key the
// host took (one typed into the prompt editor). Frozen unless a test moves
// it: keys sent back to back are typed together. Outlives the modals built
// on it.
class FakeKeys {
public:
    explicit FakeKeys(milliseconds quiet = kDefaultTypingGuard) {
        auto made = std::make_shared<KeyTiming>();
        made->quiet = quiet;
        made->now = [this] { return now; };
        made->last_key = [this] { return host_key; };
        made->redraw_after = [this](milliseconds delay) { redraws.push_back(delay); };
        timing = std::move(made);
    }
    FakeKeys(const FakeKeys&) = delete;
    FakeKeys& operator=(const FakeKeys&) = delete;

    // The user typed into the prompt editor just now.
    void TypedElsewhere() { host_key = now; }
    void Wait(milliseconds delay) { now += delay; }

    KeyClock::time_point now = KeyClock::time_point{} + std::chrono::hours(1);
    std::optional<KeyClock::time_point> host_key;
    std::vector<milliseconds> redraws;
    std::shared_ptr<const KeyTiming> timing;
};

ftx::Event LeftClick(int x, int y) {
    ftx::Mouse click;
    click.button = ftx::Mouse::Left;
    click.motion = ftx::Mouse::Pressed;
    click.x = x;
    click.y = y;
    return ftx::Event::Mouse("", click);
}

v1::GrantOffer MakeGrant(const std::string& key, const std::string& label) {
    v1::GrantOffer offer;
    offer.set_key(key);
    offer.set_label(label);
    return offer;
}

PendingPermission MakePermissionRequest() {
    PendingPermission request;
    request.request_id = "perm-1";
    request.tool_name = "bash";
    request.summary = "run make";
    request.complete = false;   // the lower-bound paragraph must render
    request.grants = {MakeGrant("bash:/usr/bin/make", "/usr/bin/make"),
                      MakeGrant("bash:/usr/bin/tail", "/usr/bin/tail")};
    return request;
}

client::PendingPermission CorePermissionRequest() {
    client::PendingPermission request;
    request.request_id = "perm-1";
    request.tool_name = "bash";
    request.plugin = "tools-bash";
    request.summary = "run make";
    request.grants = {MakeGrant("bash:/usr/bin/make", "/usr/bin/make")};
    return request;
}

// The registered renderer for `kind`, the way core finds it. `timing`: the
// typing guard's, when this call registers them (null: no guard). No
// defaulted shared_ptr: a temporary argument to a call returning a reference
// trips GCC's -Wdangling-reference.
const plugins::PromptRenderer& Renderer(plugins::PromptRendererRegistry& registry,
                                        std::string_view kind,
                                        const std::shared_ptr<const KeyTiming>& timing) {
    if (registry.Find(kind) == nullptr) {
        for (auto& renderer : MakeRenderers(&Kit(), nullptr, timing)) {
            registry.Register(std::move(renderer));
        }
    }
    return *registry.Find(kind);
}
const plugins::PromptRenderer& Renderer(plugins::PromptRendererRegistry& registry,
                                        std::string_view kind) {
    static const std::shared_ptr<const KeyTiming> kNoGuard;
    return Renderer(registry, kind, kNoGuard);
}

}  // namespace

// ---------------------------------------------------------------------------
// Permission modal (R1b-3)
// ---------------------------------------------------------------------------

TEST_CASE("permission modal: answers after the caller's request snapshot dies") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    auto request = std::make_unique<PendingPermission>(MakePermissionRequest());

    // The callback owns its copy (RunTui's does too): GrantedKeys reads the
    // request AFTER the caller's snapshot is gone.
    const PendingPermission answer_source = *request;
    std::optional<PermissionVerdict> answered;
    std::vector<std::string> keys;
    auto modal = MakePermissionModal(*request, toggles, Kit(), theme, [&](PermissionVerdict verdict) {
        answered = verdict;
        keys = toggles.GrantedKeys(answer_source);
    });

    request.reset();   // the per-frame snapshot dies; the modal must not care

    const auto frame = RenderFrame(modal);
    CHECK(frame.find("bash") != std::string::npos);
    CHECK(frame.find("may reach more") != std::string::npos);   // lower-bound obligation
    CHECK(frame.find("grants for this run") != std::string::npos);   // per-binary offers present
    // All four answers are listed, numbered in PermissionChoice order.
    CHECK(frame.find("1. allow") != std::string::npos);
    CHECK(frame.find("2. deny") != std::string::npos);
    CHECK(frame.find("3. deny with message") != std::string::npos);
    CHECK(frame.find("4. deny and stop") != std::string::npos);

    // Walk the cursor up onto the first grant (the default cursor is Allow,
    // not a grant -- see the unified-ladder test below), toggle it with
    // space, jump back to the answers with Tab, then allow: the granted key
    // is exactly what was offered, never minted.
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // Allow -> grant 1 (tail)
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // grant 1 -> grant 0 (make)
    REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));   // toggle grant 0
    REQUIRE(SendEvent(modal, ftx::Event::Tab));              // jump to Allow
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Allow);
    REQUIRE(keys.size() == 1);
    CHECK(keys[0] == "bash:/usr/bin/make");
}

TEST_CASE("permission modal: typing meant for the prompt never answers it",
          "[consent_prompts][type_ahead]") {
    // The user was mid-sentence when the modal took the keys: " after that"
    // used to be swallowed and its space approved the call.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    keys.TypedElsewhere();   // it appears mid-sentence
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    RenderFrame(modal);

    SECTION("space on an answer row picks nothing, armed or not") {
        REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));   // unarmed
        CHECK_FALSE(answered.has_value());
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // armed, cursor on an answer
        REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));
        SendEvent(modal, ftx::Event::Character(" "));
        CHECK_FALSE(answered.has_value());
    }

    SECTION("after stray text, its digits and Enter are text too; an arrow resumes") {
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // armed
        REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));
        // The host's frame wake-ups arrive between the keys: never keys.
        for (const char* key : {"o", "k", " ", "a", "2", " ", "1"}) {
            REQUIRE(SendEvent(modal, ftx::Event::Character(key)));
            SendEvent(modal, ftx::Event::Custom);
        }
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        CHECK_FALSE(answered.has_value());
        CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // deliberate: resumes
        REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(answered.has_value());
        CHECK(answered->choice == PermissionChoice::Allow);
    }

    SECTION("the host's frame wake-ups do not arm it before the pause") {
        SendEvent(modal, ftx::Event::Custom);
        REQUIRE(SendEvent(modal, ftx::Event::Return));   // the sentence's Enter
        CHECK_FALSE(answered.has_value());
    }

    SECTION("a sentence that starts with a digit answers nothing") {
        // A digit used to arm the modal and the next one to answer: "12
        // files" denied the call on its '2'.
        for (const char* key : {"1", "2", " ", "f", "i", "l", "e", "s"}) {
            REQUIRE(SendEvent(modal, ftx::Event::Character(key)));
        }
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        CHECK_FALSE(answered.has_value());
        const std::string frame = RenderFrame(modal);
        CHECK(frame.find("typing went here") != std::string::npos);
        CHECK(frame.find("❯ 1. allow") != std::string::npos);   // the cursor never moved
        REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
        CHECK_FALSE(answered.has_value());
        REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // deliberate: arms, onto deny
        CHECK_FALSE(answered.has_value());
        REQUIRE(SendEvent(modal, ftx::Event::Character("4")));   // armed: a digit answers
        REQUIRE(answered.has_value());
        CHECK(answered->choice == PermissionChoice::DenyAndStop);
    }

    SECTION("an editing key is typing: the digit after it is too") {
        // A Backspace (or ctrl+w) fixing a typo armed the modal, and the
        // sentence's next digit answered.
        keys.Wait(kDefaultTypingGuard);   // armed by the pause ...
        REQUIRE(SendEvent(modal, ftx::Event::Backspace));   // ... and typing again: taken
        REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
        CHECK_FALSE(answered.has_value());
        CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
    }

    SECTION("space still toggles a grant") {
        REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));     // arms; onto grant 1
        REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));
        CHECK(toggles.selected[1]);
        CHECK_FALSE(answered.has_value());
    }
}

TEST_CASE("permission modal: names the tool once, wraps grants, previews the change",
          "[consent_prompts][preview]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    auto request = MakePermissionRequest();
    request.tool_name = "write";
    request.grants = {MakeGrant("file_write:/p", "any file in /a/rather/long/project/path/here")};
    request.preview = "+ int main() {\n+     return 0;\n";
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    const auto frame = RenderFrame(modal, 60, 40);
    INFO(frame);
    CHECK(frame.find("permission required") == std::string::npos);   // the title says it
    CHECK(frame.find("this run") != std::string::npos);               // wrapped, not cut
    CHECK(frame.find("+ int main() {") != std::string::npos);
    CHECK(frame.find("+     return 0;") != std::string::npos);        // indentation kept
}

TEST_CASE("permission modal: Escape denies without recording grants") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });
    REQUIRE(SendEvent(modal, ftx::Event::Escape));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: with grants offered, the footer advertises the "
          "tab jump") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();  // has two grants
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    const auto frame = RenderFrame(modal);
    CHECK(frame.find("1-4: choose") != std::string::npos);
    CHECK(frame.find("tab: grants/answers") != std::string::npos);
}

TEST_CASE("permission modal: with no grants offered, the footer omits the dead "
          "tab affordance") {
    // Regression: the footer used to always advertise the grant keys, even
    // on a request with nothing to move between or toggle -- dead keys
    // advertised on the security-decision surface.
    const auto theme = TestTheme();
    GrantToggles toggles;
    auto request = MakePermissionRequest();
    request.grants.clear();
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    const auto frame = RenderFrame(modal);
    CHECK(frame.find("enter: confirm") != std::string::npos);
    CHECK(frame.find("esc: deny") != std::string::npos);
    CHECK(frame.find("tab:") == std::string::npos);
}

TEST_CASE("the typing guard never holds Escape or Ctrl+C; Tab and a click on a row act at once",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    FakeKeys keys;
    keys.TypedElsewhere();   // every prompt below appears mid-sentence

    SECTION("permission: Escape denies, Ctrl+C falls through") {
        GrantToggles toggles;
        std::optional<PermissionVerdict> answered;
        auto modal = MakePermissionModal(
            MakePermissionRequest(), toggles, Kit(), theme,
            [&](PermissionVerdict verdict) { answered = verdict; }, {}, {}, keys.timing);
        RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // typing
        CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));        // the turn's cancel
        CHECK_FALSE(answered.has_value());
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        REQUIRE(answered.has_value());
        CHECK(answered->choice == PermissionChoice::Deny);
    }
    SECTION("permission: Tab arms it") {
        GrantToggles toggles;
        std::optional<PermissionVerdict> answered;
        auto modal = MakePermissionModal(
            MakePermissionRequest(), toggles, Kit(), theme,
            [&](PermissionVerdict verdict) { answered = verdict; }, {}, {}, keys.timing);
        RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // typing
        REQUIRE(SendEvent(modal, ftx::Event::Tab));              // onto the grants, armed
        REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));   // ticks the first
        CHECK(toggles.selected[0]);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
        REQUIRE(answered.has_value());
        CHECK(answered->choice == PermissionChoice::Allow);
    }
    SECTION("permission: a click on an answer row answers while typing") {
        GrantToggles toggles;
        std::optional<PermissionVerdict> answered;
        auto modal = MakePermissionModal(
            MakePermissionRequest(), toggles, Kit(), theme,
            [&](PermissionVerdict verdict) { answered = verdict; }, {}, {}, keys.timing);
        RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // typing
        const std::string frame = RenderFrame(modal);
        const int y = ScreenLineOf(frame, "4. deny and stop");
        REQUIRE(y >= 0);
        REQUIRE(SendEvent(modal, LeftClick(5, y)));
        REQUIRE(answered.has_value());
        CHECK(answered->choice == PermissionChoice::DenyAndStop);
    }
    SECTION("confirmation: Escape picks the safe option, Ctrl+C falls through") {
        PendingConfirmation request;
        request.title = "delete the session?";
        request.options = {"delete", "cancel"};
        request.safe_option = "cancel";
        std::vector<std::string> answers;
        auto modal = MakeConfirmationModal(
            request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); },
            {}, {}, keys.timing);
        RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Return));   // the sentence's
        CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));
        CHECK(answers.empty());
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        CHECK(answers == std::vector<std::string>{"cancel"});
    }
    SECTION("approvals: Escape denies every item, Ctrl+C falls through, Tab arms") {
        std::vector<BatchReply> replies;
        std::vector<BatchItem> items(2);
        items[0].request.request_id = "i1";
        items[1].request.request_id = "i2";
        auto modal = MakePermissionBatchModal(
            std::move(items), nullptr, Kit(), theme,
            [&](BatchReply reply) { replies.push_back(std::move(reply)); }, nullptr, nullptr,
            keys.timing);
        RenderFrame(modal, 100, 40);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // typing
        CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));
        CHECK(replies.empty());
        REQUIRE(SendEvent(modal, ftx::Event::Tab));              // armed, onto i2
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
        REQUIRE(replies.size() == 1);
        REQUIRE(replies[0].answers.size() == 1);
        CHECK(replies[0].answers[0].id == "i2");
        REQUIRE(SendEvent(modal, ftx::Event::Character("x")));   // typing again
        REQUIRE(SendEvent(modal, ftx::Event::Escape));
        REQUIRE(replies.size() == 2);
        REQUIRE(replies[1].answers.size() == 1);
        CHECK(replies[1].answers[0].id == "i1");
        CHECK_FALSE(replies[1].answers[0].allow);
    }
}

TEST_CASE("permission modal: Enter while the user is typing answers nothing; after the pause "
          "it picks",
          "[consent_prompts][type_ahead]") {
    // A Return landing as the request arrives (a paste's trailing newline,
    // the end of the sentence being typed) must not approve a tool call the
    // user has not read.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    keys.TypedElsewhere();
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    RenderFrame(modal);

    REQUIRE(SendEvent(modal, ftx::Event::Return));
    keys.Wait(milliseconds(300));
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // still within the window of the last
    CHECK_FALSE(answered.has_value());

    keys.Wait(kDefaultTypingGuard);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // the user's real answer
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Allow);
}

TEST_CASE("permission modal: Escape still denies as the very first event") {
    // Denying is the safe default; only the other answers need an arming
    // delay.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });
    REQUIRE(SendEvent(modal, ftx::Event::Escape));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: nobody typing as it appears: a digit answers at once",
          "[consent_prompts][type_ahead]") {
    // THE BUG: every first character counted as typing, so 1-4 never
    // answered until an arrow was pressed.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    SECTION("no key at all") {}
    SECTION("the last key a window ago") {
        keys.TypedElsewhere();
        keys.Wait(kDefaultTypingGuard);
    }
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    const std::string frame = RenderFrame(modal);
    CHECK(frame.find("typing went here") == std::string::npos);
    CHECK(frame.find("1-4: choose") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: typing as it appears: digits are typing until the keys stop",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    keys.TypedElsewhere();
    keys.Wait(milliseconds(100));   // it appears 100 ms after the last key
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    RenderFrame(modal);

    REQUIRE(SendEvent(modal, ftx::Event::Character("4")));
    CHECK_FALSE(answered.has_value());
    std::string frame = RenderFrame(modal);
    CHECK(frame.find("typing went here") != std::string::npos);
    CHECK(frame.find("❯ 4. deny and stop") == std::string::npos);   // it picked nothing
    // A frame is booked for when it arms by itself: the footer changes then.
    REQUIRE_FALSE(keys.redraws.empty());
    CHECK(keys.redraws.back() == kDefaultTypingGuard);

    // Continuous typing keeps it from arming: each key starts the window again.
    for (int i = 0; i < 5; ++i) {
        keys.Wait(kDefaultTypingGuard - milliseconds(1));
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
        CHECK_FALSE(answered.has_value());
    }

    // The pause: the next frame drops the typing footer, and a digit answers.
    keys.Wait(kDefaultTypingGuard);
    frame = RenderFrame(modal);
    CHECK(frame.find("typing went here") == std::string::npos);
    CHECK(frame.find("1-4: choose") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Allow);
}

TEST_CASE("permission modal: a click anywhere in it arms it; one outside does not",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    keys.TypedElsewhere();
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    const std::string frame = RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // typing
    CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);

    CHECK_FALSE(SendEvent(modal, LeftClick(500, 500)));   // not on it
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
    CHECK_FALSE(answered.has_value());

    // The summary line: no row of its own, but the modal's.
    const int y = ScreenLineOf(frame, "run make");
    REQUIRE(y >= 0);
    REQUIRE(SendEvent(modal, LeftClick(5, y)));
    CHECK_FALSE(answered.has_value());   // the click only arms
    CHECK(RenderFrame(modal).find("typing went here") == std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Allow);
}

TEST_CASE("permission modal: typing_guard_ms 0 -- every key is its own at once",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys(milliseconds(0));
    keys.TypedElsewhere();
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Character("x")));   // none of its keys: still nothing
    CHECK_FALSE(answered.has_value());
    CHECK(RenderFrame(modal).find("typing went here") == std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: once armed, a digit answers directly") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));   // arms
    CHECK_FALSE(answered.has_value());
    REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: arrows walk the whole ladder -- grants then "
          "answers -- and clamp at both ends") {
    // Regression shape: arrows used to move ONLY among the four answers,
    // never reaching the grant checkboxes at all (they were Tab+Space/mouse
    // only). One cursor now walks both sections.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();   // two grants
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    // Starts on Allow -- the default ACTION, not a grant.
    CHECK(RenderFrame(modal).find("❯ 1. allow") != std::string::npos);

    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // Allow -> grant 1 (tail)
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // grant 1 -> grant 0 (make)
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // top: clamps, stays on grant 0
    CHECK(RenderFrame(modal).find("❯ 1. allow") == std::string::npos);   // off the answers entirely

    for (int i = 0; i < 6; ++i) REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));
    // grant 0 -> grant 1 -> allow -> deny -> deny w/ message -> deny and stop -> clamps
    CHECK(RenderFrame(modal).find("❯ 4. deny and stop") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));
    CHECK(RenderFrame(modal).find("❯ 3. deny with message") != std::string::npos);
    CHECK_FALSE(answered.has_value());   // moving never answers
}

TEST_CASE("permission modal: Tab jumps between the grants and the answers") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();   // two grants
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});

    // Starts among the answers (Allow); Tab jumps to the first grant.
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    CHECK(RenderFrame(modal).find("❯ 1. allow") == std::string::npos);
    // And back again, landing on the first answer (Allow).
    REQUIRE(SendEvent(modal, ftx::Event::Tab));
    CHECK(RenderFrame(modal).find("❯ 1. allow") != std::string::npos);
}

TEST_CASE("permission modal: clicking an answer row picks and submits it "
          "immediately, no arming delay") {
    // "Clicking an answer row selects and submits it" -- the capability the
    // old plain-text answer rows had no hit box to offer at all.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    const auto frame = RenderFrame(modal);
    const int y = ScreenLineOf(frame, "2. deny");
    REQUIRE(y >= 0);
    ftx::Mouse click;
    click.button = ftx::Mouse::Left;
    click.motion = ftx::Mouse::Pressed;
    click.x = 5;
    click.y = y;
    // A single click answers outright -- no separate arm-then-confirm step,
    // unlike a keyboard pick (see the arming-rule tests above): a click is
    // already the deliberate, aimed action that rule exists to require.
    REQUIRE(SendEvent(modal, ftx::Event::Mouse("", click)));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
}

TEST_CASE("permission modal: clicking a grant checkbox toggles it without "
          "answering") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    const auto frame = RenderFrame(modal);
    const int y = ScreenLineOf(frame, "/usr/bin/make");
    REQUIRE(y >= 0);
    ftx::Mouse click;
    click.button = ftx::Mouse::Left;
    click.motion = ftx::Mouse::Pressed;
    click.x = 5;
    click.y = y;
    REQUIRE(SendEvent(modal, ftx::Event::Mouse("", click)));
    CHECK_FALSE(answered.has_value());
    const auto keys = toggles.GrantedKeys(request);
    REQUIRE(keys.size() == 1);
    CHECK(keys[0] == "bash:/usr/bin/make");
}

TEST_CASE("permission modal: a passive mouse move does not arm it") {
    // THE BUG this replaces: any mouse event -- including a hover with no
    // click at all -- used to arm the modal, so a Return arriving
    // right after could answer a request the user had not deliberately
    // acted on yet.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    FakeKeys keys;
    keys.TypedElsewhere();
    auto modal = MakePermissionModal(
        request, toggles, Kit(), theme, [&](PermissionVerdict verdict) { answered = verdict; }, {},
        {}, keys.timing);
    const std::string frame = RenderFrame(modal);

    ftx::Mouse move;
    move.button = ftx::Mouse::None;
    move.motion = ftx::Mouse::Moved;
    move.x = 5;
    move.y = ScreenLineOf(frame, "run make");
    SendEvent(modal, ftx::Event::Mouse("", move));   // a hover, not a click

    REQUIRE(SendEvent(modal, ftx::Event::Return));   // still the sentence's
    CHECK_FALSE(answered.has_value());
    REQUIRE(SendEvent(modal, LeftClick(5, move.y)));   // a click arms it
    REQUIRE(SendEvent(modal, ftx::Event::Return));     // the user's real answer
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Allow);
}

TEST_CASE("permission modal: deny with message collects typed text and sends it") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));        // arms
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // opens the input
    CHECK_FALSE(answered.has_value());
    CHECK(RenderFrame(modal).find("message:") != std::string::npos);
    CHECK(RenderFrame(modal).find("enter: deny with this message") != std::string::npos);

    // Typed text -- a space included -- goes to the input, never to the
    // grant checkboxes behind it, and digits type rather than pick.
    for (const char c : std::string(" use make -j4 ")) {
        REQUIRE(SendEvent(modal, ftx::Event::Character(std::string(1, c))));
    }
    CHECK(toggles.GrantedKeys(request).empty());
    CHECK_FALSE(answered.has_value());

    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::DenyWithMessage);
    CHECK(answered->message == "use make -j4");   // trimmed
}

TEST_CASE("permission modal: Escape backs out of the message input; an empty "
          "message degrades to a plain deny") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });

    REQUIRE(SendEvent(modal, ftx::Event::ArrowDown));        // arms
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));   // opens the input
    REQUIRE(SendEvent(modal, ftx::Event::Escape));           // back, NOT a deny
    CHECK_FALSE(answered.has_value());
    CHECK(RenderFrame(modal).find("message:") == std::string::npos);

    // Ctrl+C falls through to the root's turn-cancel, input open or not.
    REQUIRE(SendEvent(modal, ftx::Event::Character("3")));
    CHECK_FALSE(SendEvent(modal, ftx::Event::CtrlC));

    REQUIRE(SendEvent(modal, ftx::Event::Return));   // nothing typed
    REQUIRE(answered.has_value());
    CHECK(answered->choice == PermissionChoice::Deny);
    CHECK(answered->message.empty());
}

// ---------------------------------------------------------------------------
// Confirmation modal
// ---------------------------------------------------------------------------

TEST_CASE("confirmation modal: renders the ask and answers the focused option") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "app_quit";
    request.title = "destroy running work?";
    request.detail = "a session still has work in flight";
    request.options = {"close anyway", "cancel"};
    request.safe_option = "cancel";

    std::vector<std::string> answers;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });

    const auto frame = RenderFrame(modal);
    CHECK(frame.find("destroy running work?") != std::string::npos);
    CHECK(frame.find("close anyway") != std::string::npos);

    // "cancel" is the safe default focus (see the dedicated test below), not
    // the destructive "close anyway" -- a bare Return answers "cancel".
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "cancel");
}

TEST_CASE("confirmation modal: default focus is the cancel option, not the "
          "destructive one") {
    // Regression: Container defaults ActiveChild() to index 0, and both real
    // call sites (close/quit's "close anyway", the picker's "delete") put
    // the destructive action first -- a reflexive Enter as the modal opened
    // fired it with no arming delay.
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "delete_session";
    request.title = "delete this session?";
    request.detail = "this cannot be undone";
    request.options = {"delete", "cancel"};
    request.safe_option = "cancel";

    std::vector<std::string> answers;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });

    RenderFrame(modal);   // ActiveChild is set at construction; render just settles the DOM
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "cancel");
}

TEST_CASE("confirmation modal: after stray text only a navigation key or a pause answers",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "wire_confirm";
    request.title = "clear the conversation?";
    request.options = {"Yes", "No"};
    std::vector<std::string> answers;
    FakeKeys keys;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); }, {},
        {}, keys.timing);
    RenderFrame(modal);
    SendEvent(modal, ftx::Event::ArrowRight);                   // arms
    SendEvent(modal, ftx::Event::ArrowLeft);
    REQUIRE(SendEvent(modal, ftx::Event::Character("x")));     // still typing elsewhere
    SendEvent(modal, ftx::Event::Custom);
    REQUIRE(SendEvent(modal, ftx::Event::Return));             // part of the typing
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    CHECK(answers.empty());
    SendEvent(modal, ftx::Event::ArrowRight);                   // deliberate: resumes
    SendEvent(modal, ftx::Event::ArrowLeft);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Yes");
}

TEST_CASE("confirmation modal: with no cancel option, the first Enter only arms it") {
    // The server's Yes/No confirms have no cancel option to default to, so
    // focus starts on "Yes" -- and a reflexive Enter (the user was mid-way
    // through submitting a message) answered it. The first Enter now arms
    // the modal, like the permission modal's rule; the second answers.
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "wire_confirm";
    request.title = "clear the conversation?";
    request.detail = "";
    request.options = {"Yes", "No"};

    std::vector<std::string> answers;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });

    // The keys are named from the start, and the held Enter says so: the
    // footer used to be empty, and the dialog looked frozen.
    CHECK(RenderFrame(modal).find("enter: confirm") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // arms
    CHECK(answers.empty());
    CHECK(RenderFrame(modal).find("enter again: confirm") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Yes");
}

TEST_CASE("confirmation modal: a sentence typed as it opens answers nothing",
          "[consent_prompts][type_ahead]") {
    // As in the permission modal and the list: a character is typing, so
    // the sentence's Enters that follow cannot confirm the focused option.
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "wire_confirm";
    request.title = "clear the conversation?";
    request.options = {"Yes", "No"};
    std::vector<std::string> answers;
    FakeKeys keys;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); }, {},
        {}, keys.timing);
    RenderFrame(modal);
    for (const char* key : {"y", "e", "s", " ", "1"}) {
        REQUIRE(SendEvent(modal, ftx::Event::Character(key)));
    }
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    CHECK(answers.empty());
    CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
    SendEvent(modal, ftx::Event::ArrowRight);   // deliberate: arms
    SendEvent(modal, ftx::Event::ArrowLeft);
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Yes");
}

TEST_CASE("confirmation modal: an editing key is typing", "[consent_prompts][type_ahead]") {
    // A Backspace fixing a typo armed it, and the sentence's Enter then
    // confirmed the focused option.
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "wire_confirm";
    request.title = "clear the conversation?";
    request.options = {"Yes", "No"};
    std::vector<std::string> answers;
    FakeKeys keys;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); }, {},
        {}, keys.timing);
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Backspace));   // typing: taken, answering nothing
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // the sentence's
    CHECK(answers.empty());
    keys.Wait(kDefaultTypingGuard);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // no safe option: the first only arms
    CHECK(answers.empty());
    REQUIRE(SendEvent(modal, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Yes");
}

TEST_CASE("confirmation modal: the typing guard -- idle, typing, a click, no guard",
          "[consent_prompts][type_ahead]") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.kind = "delete_session";
    request.title = "delete this session?";
    request.detail = "this cannot be undone";
    request.options = {"delete", "cancel"};
    request.safe_option = "cancel";
    std::vector<std::string> answers;
    const auto make = [&](const FakeKeys& keys) {
        return MakeConfirmationModal(
            request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); },
            {}, {}, keys.timing);
    };

    SECTION("nobody typing as it appears: Enter answers at once") {
        FakeKeys keys;
        auto modal = make(keys);
        CHECK(RenderFrame(modal).find("typing went here") == std::string::npos);
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(answers.size() == 1);
        CHECK(answers[0] == "cancel");
    }
    SECTION("typing as it appears: Enter is the sentence's until the keys stop") {
        FakeKeys keys;
        keys.TypedElsewhere();
        auto modal = make(keys);
        RenderFrame(modal);
        for (int i = 0; i < 4; ++i) {
            REQUIRE(SendEvent(modal, ftx::Event::Return));
            keys.Wait(kDefaultTypingGuard - milliseconds(1));
        }
        CHECK(answers.empty());
        CHECK(RenderFrame(modal).find("typing went here") != std::string::npos);
        REQUIRE_FALSE(keys.redraws.empty());
        CHECK(keys.redraws.back() == milliseconds(1));   // the tick that arms it
        keys.Wait(milliseconds(1));
        CHECK(RenderFrame(modal).find("enter: confirm") != std::string::npos);
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(answers.size() == 1);
        CHECK(answers[0] == "cancel");
    }
    SECTION("a click anywhere in it arms it") {
        FakeKeys keys;
        keys.TypedElsewhere();
        auto modal = make(keys);
        const std::string frame = RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        CHECK(answers.empty());
        const int y = ScreenLineOf(frame, "this cannot be undone");
        REQUIRE(y >= 0);
        SendEvent(modal, LeftClick(10, y));   // the detail line: no button there
        CHECK(answers.empty());
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(answers.size() == 1);
        CHECK(answers[0] == "cancel");
    }
    SECTION("typing_guard_ms 0: Enter answers while typing") {
        FakeKeys keys(milliseconds(0));
        keys.TypedElsewhere();
        auto modal = make(keys);
        RenderFrame(modal);
        REQUIRE(SendEvent(modal, ftx::Event::Return));
        REQUIRE(answers.size() == 1);
        CHECK(answers[0] == "cancel");
    }
}

TEST_CASE("confirmation modal: with a cancel option the footer names every answering key",
          "[consent_prompts]") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.title = "delete the session?";
    request.options = {"delete", "cancel"};
    request.safe_option = "cancel";
    auto modal = MakeConfirmationModal(request, Kit(), theme, [](const std::string&) {});
    const auto frame = RenderFrame(modal);
    CHECK(frame.find("\u2190/\u2192: choose") != std::string::npos);
    CHECK(frame.find("enter: confirm") != std::string::npos);
    CHECK(frame.find("esc: cancel") != std::string::npos);
}

TEST_CASE("confirmation modal: the safe option is the one the request names, whatever its "
          "wording",
          "[consent_prompts][safe_option]") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.title = "trust this directory?";
    request.options = {"Trust", "Keep it untrusted"};
    request.safe_option = "Keep it untrusted";
    std::vector<std::string> answers;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });
    // The footer names the option Escape picks.
    CHECK(RenderFrame(modal).find("esc: Keep it untrusted") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Escape));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Keep it untrusted");

    // Focus starts there too: a bare Enter answers it, not "Trust".
    answers.clear();
    auto again = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });
    RenderFrame(again);
    REQUIRE(SendEvent(again, ftx::Event::Return));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0] == "Keep it untrusted");
}

TEST_CASE("confirmation modal: an option worded \"cancel\" is not safe unless the request says so",
          "[consent_prompts][safe_option]") {
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.title = "cancel the deployment?";
    request.options = {"cancel", "keep running"};   // "cancel" acts here
    std::vector<std::string> answers;
    auto modal = MakeConfirmationModal(
        request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });
    CHECK(RenderFrame(modal).find("esc:") == std::string::npos);
    CHECK_FALSE(SendEvent(modal, ftx::Event::Escape));   // not an answer
    CHECK(answers.empty());
}

TEST_CASE("consent prompts: a payload's safe option counts only when it was offered",
          "[consent_prompts][safe_option]") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    const std::vector<std::string> options = {"Yes", "No"};
    const auto make = [&](const std::string& safe, std::optional<plugins::PromptReply>& reply) {
        return Renderer(registry, "confirmation")
            .Make({.kind = "confirmation",
                   .payload = client::ConfirmationPayload("command_confirmation", "/clear", "",
                                                          options, safe)},
                  theme, [&reply](plugins::PromptReply r) { reply = std::move(r); });
    };
    std::optional<plugins::PromptReply> offered;
    auto modal = make("No", offered);
    RenderFrame(modal);
    REQUIRE(SendEvent(modal, ftx::Event::Escape));
    REQUIRE(offered.has_value());
    CHECK(client::ConfirmationChoice(options, *offered) == "No");

    std::optional<plugins::PromptReply> invented;
    auto other = make("Maybe", invented);
    RenderFrame(other);
    CHECK_FALSE(SendEvent(other, ftx::Event::Escape));   // no safe option: not an answer
    CHECK_FALSE(invented.has_value());
}

TEST_CASE("permission modal: a preview taller than the screen leaves the answers in view",
          "[consent_prompts][preview]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    auto request = MakePermissionRequest();
    request.grants.clear();
    for (int i = 0; i < 60; ++i) request.preview += "+ line " + std::to_string(i) + "\n";
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    const auto frame = RenderFrame(modal, 80, 24);
    CHECK(frame.find("1. ") != std::string::npos);
    CHECK(frame.find("4. ") != std::string::npos);
    CHECK(frame.find("run make") != std::string::npos);   // the summary still leads
}

TEST_CASE("permission modal: a rebuild keeps the caller's ticked grants",
          "[consent_prompts][regression]") {
    // The factory used to reassign the caller's toggles on every build.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    auto modal = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // arms; onto the last grant
    REQUIRE(SendEvent(modal, ftx::Event::Character(" ")));
    REQUIRE(toggles.selected.size() == 2);
    REQUIRE(toggles.selected[1]);
    auto rebuilt = MakePermissionModal(request, toggles, Kit(), theme, [](PermissionVerdict) {});
    CHECK(toggles.selected[1]);
    CHECK(RenderFrame(rebuilt).find("[x] ") != std::string::npos);
}


// ---------------------------------------------------------------------------
// The prompt kinds: core's payload in, the plugin's answer out
// ---------------------------------------------------------------------------

TEST_CASE("consent prompts: core's permission payload renders and Allow answers allow") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();   // outlives the component (the contract)
    const auto request = CorePermissionRequest();
    std::optional<plugins::PromptReply> reply;
    auto modal = Renderer(registry, "permission")
                     .Make({.kind = "permission",
                            .payload = client::PermissionPayload(request),
                            .asker = "build"},
                           theme, [&](plugins::PromptReply r) { reply = std::move(r); });
    const auto frame = RenderFrame(modal);
    CHECK(frame.find("bash") != std::string::npos);
    // The owning plugin rides the payload: a tool name alone does not say whose.
    CHECK(frame.find("tools-bash") != std::string::npos);
    CHECK(frame.find("/usr/bin/make") != std::string::npos);

    // Nobody typing (the renderers without a guard): the first key answers.
    REQUIRE(SendEvent(modal, ftx::Event::Character('1')));   // allow
    REQUIRE(reply.has_value());
    CHECK(reply->outcome == v1::PROMPT_OUTCOME_ANSWERED);
    CHECK(reply->answer.value("decision", "") == "allow");
    CHECK(reply->answer.value("granted_keys", nlohmann::json::array()).empty());
}

TEST_CASE("consent prompts: core's confirmation payload renders and answers the choice") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    const std::vector<std::string> options = {"delete", "cancel"};
    std::optional<plugins::PromptReply> reply;
    auto modal =
        Renderer(registry, "confirmation")
            .Make({.kind = "confirmation",
                   .payload = client::ConfirmationPayload("delete_session", "delete it?", "",
                                                          options, "cancel")},
                  theme, [&](plugins::PromptReply r) { reply = std::move(r); });
    CHECK(RenderFrame(modal).find("delete it?") != std::string::npos);
    REQUIRE(SendEvent(modal, ftx::Event::Return));   // the safe default: cancel
    REQUIRE(reply.has_value());
    CHECK(client::ConfirmationChoice(options, *reply) == "cancel");
}

TEST_CASE("consent prompts: core reads anything but an offered option as do-not-proceed") {
    const std::vector<std::string> options = {"Yes", "No"};
    using Reply = plugins::PromptReply;
    CHECK(client::ConfirmationChoice(options, Reply{v1::PROMPT_OUTCOME_ANSWERED,
                                                    {{"chosen", "Yes"}}}) == "Yes");
    CHECK(client::ConfirmationChoice(options, Reply{v1::PROMPT_OUTCOME_ANSWERED,
                                                    {{"chosen", "maybe"}}}).empty());
    CHECK(client::ConfirmationChoice(options, Reply{v1::PROMPT_OUTCOME_ANSWERED, "Yes"}).empty());
    CHECK(client::ConfirmationChoice(options, Reply{v1::PROMPT_OUTCOME_UNAVAILABLE,
                                                    {{"chosen", "Yes"}}}).empty());
}

TEST_CASE("consent prompts: no renderer, or a throwing one, builds no modal") {
    plugins::PromptRendererRegistry registry;
    CHECK(client::MakeConsentModal(registry, "permission", nlohmann::json::object(), "",
                                   TestTheme(), [](plugins::PromptReply) {}) == nullptr);

    struct Throwing final : plugins::PromptRenderer {
        std::string_view kind() const override { return "permission"; }
        ftxui::Component Make(const plugins::PromptView&, const Theme&,
                              std::function<void(plugins::PromptReply)>) const override {
            throw std::runtime_error("boom");
        }
    };
    registry.Register(std::make_unique<Throwing>());
    CHECK(client::MakeConsentModal(registry, "permission", nlohmann::json::object(), "",
                                   TestTheme(), [](plugins::PromptReply) {}) == nullptr);
}


TEST_CASE("consent prompts: a modal's answer goes out once; a refused one is retried",
          "[consent_prompts]") {
    // The modal stays up until the next maintenance pass, and keys already
    // queued in the same burst still reach it: each could answer again.
    using Reply = plugins::PromptReply;
    std::vector<v1::PromptOutcome> sends;
    bool accept = false;
    const auto reply = client::SendOnce([&](const Reply& r) {
        sends.push_back(r.outcome);
        return accept;
    });

    reply(Reply{v1::PROMPT_OUTCOME_DISMISSED, nullptr});   // refused: a stalled stream
    reply(Reply{v1::PROMPT_OUTCOME_DISMISSED, nullptr});   // the retry
    CHECK(sends.size() == 2);

    accept = true;
    reply(Reply{v1::PROMPT_OUTCOME_ANSWERED, {{"chosen", "Yes"}}});   // goes out
    reply(Reply{v1::PROMPT_OUTCOME_ANSWERED, {{"chosen", "No"}}});    // same burst: dropped
    reply(Reply{v1::PROMPT_OUTCOME_DISMISSED, nullptr});
    REQUIRE(sends.size() == 3);
    CHECK(sends.back() == v1::PROMPT_OUTCOME_ANSWERED);
}

// ---------------------------------------------------------------------------
// Approvals across a unit: another member's question is marked, and several
// waiting permissions are one batched list
// ---------------------------------------------------------------------------

namespace {

plugins::PromptOrigin ChildOrigin(bool elsewhere = true) {
    plugins::PromptOrigin origin;
    origin.session_id = "s-child";
    origin.path = {{"s-root", "auth-refactor"}, {"s-mid", "explore-api"},
                   {"s-child", "find callers"}};
    origin.elsewhere = elsewhere;
    return origin;
}

// A unit's waiting permission, as AppState::UnitPrompts gives it.
client::AppState::UnitPrompt UnitPermission(const std::string& id, const std::string& session,
                                            const std::string& title, bool shown,
                                            std::vector<v1::GrantOffer> grants = {}) {
    client::AppState::UnitPrompt prompt;
    prompt.session_id = session;
    prompt.asker = shown ? "build" : "research";
    prompt.path = {{"s-root", "auth-refactor"}};
    if (session != "s-root") prompt.path.push_back({session, title});
    prompt.shown = shown;
    client::PendingPermission request;
    request.request_id = id;
    request.tool_name = "bash";
    request.plugin = "tools-bash";
    request.summary = "run " + id;
    request.complete = true;
    request.grants = std::move(grants);
    prompt.request = std::move(request);
    return prompt;
}

// The batch modal over three items: the root's own, and two children's.
struct BatchHarness {
    BatchHarness() {
        // Set in the body, not as a member initializer: a lambda holding
        // test macros there trips GCC's parser.
        send = [this](const std::string& session_id, const client::PendingPermission& request,
                      const plugins::PromptReply& reply) { return Record(session_id, request, reply); };
        std::vector<client::AppState::UnitPrompt> prompts = {
            UnitPermission("r1", "s-root", "", /*shown=*/true),
            UnitPermission("c1", "s-c1", "find callers", false,
                           {MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *")}),
            UnitPermission("c2", "s-c2", "read docs", false)};
        for (const auto& prompt : prompts) batch.items.emplace(prompt.key(), prompt);
        payload = client::PermissionBatchPayload(prompts);
        modal = Renderer(registry, "permission_batch", keys.timing)
                    .Make({.kind = "permission_batch", .payload = payload, .asker = ""}, theme,
                          [this](plugins::PromptReply reply) {
                              replies.push_back(reply);
                              if (client::ApplyPermissionBatchReply(send, batch, reply)) ++opened;
                          });
    }

    // What core sent per request: its decision and the keys it granted --
    // the same reading core's sender applies (AnswerPermissionFromReply).
    bool Record(const std::string& session_id, const client::PendingPermission& request,
                const plugins::PromptReply& reply) {
        if (session_id.empty()) return false;
        std::string decision = "deny";
        std::vector<std::string> keys;
        if (reply.outcome == v1::PROMPT_OUTCOME_ANSWERED && reply.answer.is_object() &&
            reply.answer.value("decision", "") == "allow") {
            decision = "allow";
            for (const auto& key : reply.answer.value("granted_keys", nlohmann::json::array())) {
                for (const auto& offer : request.grants) {
                    if (offer.key() == key.get<std::string>()) keys.push_back(offer.key());
                }
            }
        }
        sent[request.request_id] = {decision, keys};
        return true;
    }

    FakeKeys keys;   // nobody typing: the list takes its keys at once
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> sent;
    client::PermissionSend send;
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    client::PermissionBatch batch;
    nlohmann::json payload;
    std::vector<plugins::PromptReply> replies;
    int opened = 0;
    ftxui::Component modal;
};

}  // namespace

TEST_CASE("approvals: another member's permission is marked, the shown one's is not",
          "[consent_prompts][unit]") {
    const auto theme = TestTheme();
    GrantToggles toggles;
    auto marked = MakePermissionModal(MakePermissionRequest(), toggles, Kit(), theme,
                                      [](PermissionVerdict) {}, "research", ChildOrigin());
    const auto frame = RenderFrame(marked, 80, 40);
    INFO(frame);
    CHECK(frame.find("⤷ from research › \"find callers\"") != std::string::npos);
    CHECK(frame.find("in auth-refactor › explore-api › find callers") != std::string::npos);
    // The badge leads: above the tool line.
    CHECK(ScreenLineOf(frame, "⤷ from research") < ScreenLineOf(frame, "bash"));

    GrantToggles own_toggles;
    auto own = MakePermissionModal(MakePermissionRequest(), own_toggles, Kit(), theme,
                                   [](PermissionVerdict) {}, "build", ChildOrigin(false));
    CHECK(RenderFrame(own, 80, 40).find("⤷") == std::string::npos);

    // A confirmation from another member is marked the same way.
    PendingConfirmation confirm;
    confirm.title = "clear the context?";
    confirm.options = {"yes", "cancel"};
    confirm.safe_option = "cancel";
    auto confirmation = MakeConfirmationModal(confirm, Kit(), theme, [](std::string) {},
                                              "research", ChildOrigin());
    CHECK(RenderFrame(confirmation, 80, 30).find("⤷ from research") != std::string::npos);
}

TEST_CASE("approvals: a prompt's marking follows the member shown, not the one it was built for",
          "[consent_prompts][unit]") {
    // A child's question built while the child is shown reads as the
    // shown session's own. Showing another member must re-mark it as the
    // child's, and showing the child again must unmark it: its key moves
    // with the marking, so the modal is rebuilt each time, and a batch
    // over it no longer stands.
    plugins::PromptRendererRegistry registry;
    Renderer(registry, "permission");
    const Theme theme = TestTheme();
    const auto build = [&](const client::AppState::UnitPrompt& prompt) {
        const auto& request = std::get<client::PendingPermission>(prompt.request);
        auto modal = client::MakeConsentModal(registry, "permission",
                                              client::PermissionPayload(request), prompt.asker,
                                              theme, [](plugins::PromptReply) {},
                                              client::OriginOf(prompt));
        REQUIRE(modal != nullptr);
        return RenderFrame(modal, 80, 30);
    };
    const auto marked = [](const std::string& frame) {
        return frame.find("⤷ from") != std::string::npos;
    };

    // Built while member A (the child) is shown: its own, unmarked.
    auto prompt = UnitPermission("c1", "s-c1", "find callers", /*shown=*/true);
    const std::string built_for = client::PromptUiKey(prompt);
    CHECK_FALSE(client::OriginOf(prompt).elsewhere);
    CHECK_FALSE(marked(build(prompt)));
    const auto root = UnitPermission("r1", "s-root", "", /*shown=*/false);
    client::PermissionBatch batch;
    batch.items.emplace(root.key(), root);
    batch.items.emplace(prompt.key(), prompt);
    CHECK(client::PermissionBatchStands(batch, {root, prompt}));

    // Member B (the root) shown: another member's question now, marked.
    prompt.shown = false;
    auto root_shown = root;
    root_shown.shown = true;
    CHECK(client::PromptUiKey(prompt) != built_for);   // the modal is rebuilt
    CHECK(client::OriginOf(prompt).elsewhere);
    CHECK(marked(build(prompt)));
    CHECK_FALSE(client::PermissionBatchStands(batch, {root_shown, prompt}));
    const auto rebatched = client::PermissionBatchPayload({root_shown, prompt});
    CHECK(rebatched["items"][1]["origin"]["elsewhere"] == true);
    CHECK(rebatched["items"][0]["origin"]["elsewhere"] == false);

    // A shown again: unmarked, as it was built.
    prompt.shown = true;
    CHECK(client::PromptUiKey(prompt) == built_for);
    CHECK_FALSE(client::OriginOf(prompt).elsewhere);
    CHECK_FALSE(marked(build(prompt)));
    CHECK(client::PermissionBatchStands(batch, {root, prompt}));
}

TEST_CASE("approvals: a prompt built before its asker was known is rebuilt naming it",
          "[consent_prompts][unit]") {
    // A member's first attach can carry its parked question ahead of the
    // metadata that names its preset: a modal built then reads "another
    // session". The name landing moves the modal's build key -- it is
    // rebuilt naming the asker -- but not what the reveal gate holds it on
    // (PromptRevealKey): the same question. A batch over it still stands,
    // and takes the name for an in-place rebuild.
    plugins::PromptRendererRegistry registry;
    Renderer(registry, "permission");
    const Theme theme = TestTheme();
    const auto build = [&](const client::AppState::UnitPrompt& prompt) {
        const auto& request = std::get<client::PendingPermission>(prompt.request);
        auto modal = client::MakeConsentModal(registry, "permission",
                                              client::PermissionPayload(request), prompt.asker,
                                              theme, [](plugins::PromptReply) {},
                                              client::OriginOf(prompt));
        REQUIRE(modal != nullptr);
        return RenderFrame(modal, 80, 30);
    };

    auto prompt = UnitPermission("c1", "s-c1", "find callers", /*shown=*/false);
    prompt.asker.clear();
    const std::string built_for = client::PromptUiKey(prompt);
    const std::string shown_for = client::PromptRevealKey(prompt);
    CHECK(build(prompt).find("⤷ from another session") != std::string::npos);
    const auto root = UnitPermission("r1", "s-root", "", /*shown=*/true);
    client::PermissionBatch batch;
    batch.items.emplace(root.key(), root);
    batch.items.emplace(prompt.key(), prompt);
    CHECK(client::PermissionBatchStands(batch, {root, prompt}));

    prompt.asker = "research";
    CHECK(client::PromptUiKey(prompt) != built_for);       // the modal is rebuilt
    CHECK(client::PromptRevealKey(prompt) == shown_for);   // still the one shown
    const std::string frame = build(prompt);
    INFO(frame);
    CHECK(frame.find("⤷ from research") != std::string::npos);
    CHECK(frame.find("another session") == std::string::npos);
    CHECK(client::PermissionBatchStands(batch, {root, prompt}));
    CHECK(client::RenameBatchItems(batch, {root, prompt}));
    CHECK(batch.items.at(prompt.key()).asker == "research");
    CHECK_FALSE(client::RenameBatchItems(batch, {root, prompt}));   // named once
    // What the in-place rebuild lists: the batch's own items, named now.
    const auto relisted =
        client::PermissionBatchPayload({batch.items.at(root.key()), batch.items.at(prompt.key())});
    CHECK(relisted["items"][1]["asker"] == "research");
}

TEST_CASE("approvals: core's origin reaches the renderer; an unnamed asker still reads as someone",
          "[consent_prompts][unit]") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    const auto request = CorePermissionRequest();
    const auto payload = client::PermissionPayload(request);
    plugins::PromptOrigin origin = ChildOrigin();
    origin.path.back().title.clear();
    auto modal = Renderer(registry, "permission")
                     .Make({.kind = "permission", .payload = payload, .asker = "", .origin = origin},
                           theme, [](plugins::PromptReply) {});
    const auto frame = RenderFrame(modal, 80, 30);
    INFO(frame);
    CHECK(frame.find("⤷ from another session") != std::string::npos);
    CHECK(frame.find("explore-api › s-child") != std::string::npos);   // its id stands in

    // A long title (a launch's is its task) is cut, the tool kept in view.
    origin.path.back().title = std::string(200, 'x');
    auto long_title = Renderer(registry, "permission")
                          .Make({.kind = "permission", .payload = payload, .asker = "general",
                                 .origin = origin},
                                theme, [](plugins::PromptReply) {});
    const auto cut = RenderFrame(long_title, 80, 30);
    INFO(cut);
    CHECK(cut.find(std::string(31, 'x') + "…") != std::string::npos);
    CHECK(cut.find(std::string(40, 'x')) == std::string::npos);
}

TEST_CASE("approvals: the batch lists every waiting permission, children's marked",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    const auto frame = RenderFrame(h.modal, 100, 40);
    INFO(frame);
    CHECK(frame.find("3 of 3 waiting") != std::string::npos);
    CHECK(frame.find("run r1") != std::string::npos);
    CHECK(frame.find("run c1") != std::string::npos);
    CHECK(frame.find("run c2") != std::string::npos);
    CHECK(frame.find("⤷ from research › \"find callers\"") != std::string::npos);
    CHECK(frame.find("⤷ from research › \"read docs\"") != std::string::npos);
    // The root's own is not marked: exactly the two children's badges.
    std::size_t badges = 0;
    for (auto at = frame.find("⤷"); at != std::string::npos; at = frame.find("⤷", at + 1)) {
        ++badges;
    }
    CHECK(badges == 2);
}

TEST_CASE("approvals: each item is answered on its own -- a mix of allow and deny",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowUp));          // arms; stays on r1
    CHECK(h.replies.empty());
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('1')));   // allow r1
    REQUIRE(h.sent.size() == 1);
    CHECK(h.sent.at("r1").first == "allow");
    // The cursor moved on to the next waiting item: c1, denied.
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('2')));
    CHECK(h.sent.at("c1").first == "deny");
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('1')));   // c2
    CHECK(h.sent.at("c2").first == "allow");
    CHECK(h.batch.answered == std::set<std::string>{"s-root/r1", "s-c1/c1", "s-c2/c2"});
    // An item answered is never answered again, whatever the keys say.
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowUp));
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('2')));
    CHECK(h.sent.at("c1").first == "deny");
    CHECK(h.sent.size() == 3);
    const auto frame = RenderFrame(h.modal, 100, 40);
    CHECK(frame.find("0 of 3 waiting") != std::string::npos);
}

TEST_CASE("approvals: allow all and deny all answer every item still waiting",
          "[consent_prompts][unit][batch]") {
    SECTION("allow all, after one was denied") {
        BatchHarness h;
        REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));        // arms; to c1
        REQUIRE(SendEvent(h.modal, ftx::Event::Character('2')));   // deny c1
        REQUIRE(SendEvent(h.modal, ftx::Event::Character('3')));   // the rest
        CHECK(h.sent.at("c1").first == "deny");
        CHECK(h.sent.at("r1").first == "allow");
        CHECK(h.sent.at("c2").first == "allow");
    }
    SECTION("deny all") {
        BatchHarness h;
        REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));
        REQUIRE(SendEvent(h.modal, ftx::Event::Character('4')));
        REQUIRE(h.sent.size() == 3);
        for (const auto& [id, answer] : h.sent) CHECK(answer.first == "deny");
    }
    SECTION("Escape denies every item still waiting, even as the first key") {
        BatchHarness h;
        REQUIRE(SendEvent(h.modal, ftx::Event::Escape));
        REQUIRE(h.sent.size() == 3);
        for (const auto& [id, answer] : h.sent) CHECK(answer.first == "deny");
    }
}

TEST_CASE("approvals: an item's grant for the run rides only its allow, only what it offered",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));        // arms; to c1
    REQUIRE(SendEvent(h.modal, ftx::Event::Character(" ")));   // tick its offer
    const auto frame = RenderFrame(h.modal, 100, 40);
    INFO(frame);
    CHECK(frame.find("[x] allow /usr/bin/rg * · this run") != std::string::npos);
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('3')));   // allow all
    CHECK(h.sent.at("c1").second == std::vector<std::string>{"bash:/usr/bin/rg"});
    CHECK(h.sent.at("r1").second.empty());
    CHECK(h.sent.at("c2").second.empty());
}

TEST_CASE("approvals: open hands an item to its own prompt; the list has no text field",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));     // arms; to c1
    REQUIRE(SendEvent(h.modal, ftx::Event::Return));        // open c1
    CHECK(h.opened == 1);
    CHECK(h.batch.opened == "s-c1/c1");
    CHECK(h.batch.answered.count("s-c1/c1") == 1);   // its own prompt answers it
    CHECK(h.sent.empty());
    // Text typed into the list is typing, not answers: until a navigation
    // key, nothing is sent.
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('x')));
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('1')));
    CHECK(h.sent.empty());
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('1')));
    CHECK(h.sent.size() == 1);
}

TEST_CASE("approvals: a batch's fault or dismissal denies every item not answered yet",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('1')));   // c1 allowed
    CHECK_FALSE(client::ApplyPermissionBatchReply(
        h.send, h.batch, plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}));
    CHECK(h.sent.at("c1").first == "allow");
    CHECK(h.sent.at("r1").first == "deny");
    CHECK(h.sent.at("c2").first == "deny");
    // A reply naming no item of the batch, or a malformed one, answers nothing.
    client::PermissionBatch other;
    CHECK_FALSE(client::ApplyPermissionBatchReply(
        h.send, other,
        plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED,
                             {{"answers", {{{"id", "nope"}, {"decision", "allow"}}}}}}));
    CHECK(h.sent.count("nope") == 0);
}

TEST_CASE("approvals: the batch's keys are declared, rebindable actions",
          "[consent_prompts][unit][batch]") {
    plugins::PromptRendererRegistry registry;
    const auto& renderer = Renderer(registry, "permission_batch");
    std::set<std::string> ids;
    for (const auto& action : renderer.Actions()) {
        ids.insert(action.id);
        CHECK_FALSE(action.default_key.empty());
        CHECK_FALSE(action.description.empty());
        // Terminal-safe: none of the prompt's word motions.
        for (const char* banned : {"alt+left", "alt+right", "alt+b", "alt+f"}) {
            CHECK(action.default_key != banned);
        }
    }
    CHECK(ids == std::set<std::string>{kBatchAllow, kBatchDeny, kBatchAllowAll, kBatchDenyAll,
                                       kBatchGrant, kBatchOpen});
    // The single prompts declare none.
    CHECK(Renderer(registry, "permission").Actions().empty());
}

TEST_CASE("approvals: prose that starts with an action key answers nothing",
          "[consent_prompts][unit][batch][type_ahead][regression]") {
    // The first action key armed the list and the second answered: "12
    // files" denied the item on its '2' (with the old letter keys, "add
    // tests" did on its 'd').
    BatchHarness h;
    SendEvent(h.modal, ftx::Event::Backspace);   // an editing key arms nothing
    for (const char c : std::string("12 files")) {
        REQUIRE(SendEvent(h.modal, ftx::Event::Character(std::string(1, c))));
    }
    REQUIRE(SendEvent(h.modal, ftx::Event::Return));   // the sentence's Enter
    REQUIRE(SendEvent(h.modal, ftx::Event::Character("3")));
    CHECK(h.sent.empty());
    CHECK(h.opened == 0);
    CHECK(RenderFrame(h.modal, 100, 40).find("typing went here") != std::string::npos);
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowUp));   // deliberate: arms, on r1
    CHECK(h.sent.empty());
    REQUIRE(SendEvent(h.modal, ftx::Event::Character("2")));
    REQUIRE(h.sent.size() == 1);
    CHECK(h.sent.at("r1").first == "deny");
}

TEST_CASE("approvals: the typing guard -- idle, typing, a click, Enter, no guard",
          "[consent_prompts][unit][batch][type_ahead]") {
    const Theme theme = TestTheme();   // outlives the lists (the contract)
    SECTION("nobody typing as it appears: a digit answers at once") {
        BatchHarness h;
        CHECK(RenderFrame(h.modal, 100, 40).find("typing went here") == std::string::npos);
        REQUIRE(SendEvent(h.modal, ftx::Event::Character("1")));
        REQUIRE(h.sent.size() == 1);
        CHECK(h.sent.at("r1").first == "allow");
    }
    SECTION("typing as it appears: digits and Enter are typing until the keys stop") {
        FakeKeys keys;
        keys.TypedElsewhere();
        std::vector<BatchReply> replies;
        std::vector<BatchItem> items(2);
        items[0].request.request_id = "i1";
        items[1].request.request_id = "i2";
        auto modal = MakePermissionBatchModal(
            std::move(items), nullptr, Kit(), theme,
            [&](BatchReply reply) { replies.push_back(std::move(reply)); }, nullptr, nullptr,
            keys.timing);
        RenderFrame(modal, 100, 40);
        // allow, allow all, open -- every one typing
        for (const auto& key :
             {ftx::Event::Character("1"), ftx::Event::Character("3"), ftx::Event::Return}) {
            keys.Wait(milliseconds(200));
            REQUIRE(SendEvent(modal, key));
        }
        CHECK(replies.empty());   // nothing allowed, nothing opened
        CHECK(RenderFrame(modal, 100, 40).find("typing went here") != std::string::npos);
        keys.Wait(kDefaultTypingGuard);
        CHECK(RenderFrame(modal, 100, 40).find("typing went here") == std::string::npos);
        REQUIRE(SendEvent(modal, ftx::Event::Character("1")));
        REQUIRE(replies.size() == 1);
        REQUIRE(replies[0].answers.size() == 1);
        CHECK(replies[0].answers[0].id == "i1");
        CHECK(replies[0].answers[0].allow);
    }
    SECTION("a click anywhere in the list arms it") {
        BatchHarness h;
        h.keys.TypedElsewhere();
        const std::string frame = RenderFrame(h.modal, 100, 40);   // it shows
        REQUIRE(SendEvent(h.modal, ftx::Event::Character("1")));   // typing
        CHECK(h.sent.empty());
        const int y = ScreenLineOf(frame, "waiting --");   // the header: no item
        REQUIRE(y >= 0);
        REQUIRE(SendEvent(h.modal, LeftClick(10, y)));
        CHECK(h.sent.empty());   // the click only arms
        REQUIRE(SendEvent(h.modal, ftx::Event::Character("1")));
        REQUIRE(h.sent.size() == 1);
        CHECK(h.sent.at("r1").first == "allow");
    }
    SECTION("typing_guard_ms 0: an action key answers while typing") {
        FakeKeys keys(milliseconds(0));
        keys.TypedElsewhere();
        std::vector<BatchReply> replies;
        std::vector<BatchItem> items(1);
        items[0].request.request_id = "i1";
        auto modal = MakePermissionBatchModal(
            std::move(items), nullptr, Kit(), theme,
            [&](BatchReply reply) { replies.push_back(std::move(reply)); }, nullptr, nullptr,
            keys.timing);
        RenderFrame(modal, 100, 40);
        REQUIRE(SendEvent(modal, ftx::Event::Character("2")));
        REQUIRE(replies.size() == 1);
        REQUIRE(replies[0].answers.size() == 1);
        CHECK_FALSE(replies[0].answers[0].allow);
    }
}

namespace {

// A frame with the hint row's no-break spaces read as spaces.
std::string Spaced(std::string frame) {
    for (auto at = frame.find("\u00a0"); at != std::string::npos; at = frame.find("\u00a0", at)) {
        frame.replace(at, 2, " ");
    }
    return frame;
}

}  // namespace

TEST_CASE("approvals: the hint row names the digits, and wraps only between two hints",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    const std::string frame = Spaced(RenderFrame(h.modal, 120, 40));
    INFO(frame);
    CHECK(frame.find("1: allow  ·  2: deny  ·  3: allow all  ·  4: deny all") !=
          std::string::npos);
    // The row is wider than the modal: "space: grant" wrapped whole.
    CHECK(frame.find("space: grant") != std::string::npos);
    CHECK(frame.find("esc: deny all") != std::string::npos);
}

namespace {

// keybindings.json as the list reads it: each action on one plain key.
class FixedKeys final : public plugins::ActionKeys {
public:
    explicit FixedKeys(std::map<std::string, std::string, std::less<>> keys)
        : keys_(std::move(keys)) {}
    bool Matches(std::string_view action, const ftx::Event& event) const override {
        const auto at = keys_.find(action);
        return at != keys_.end() && !at->second.empty() &&
               event == ftx::Event::Character(at->second);
    }
    std::string KeyFor(std::string_view action) const override {
        const auto at = keys_.find(action);
        return at == keys_.end() ? std::string() : at->second;
    }

private:
    std::map<std::string, std::string, std::less<>> keys_;
};

}  // namespace

TEST_CASE("approvals: a rebound key answers once armed; its default no longer does",
          "[consent_prompts][batch]") {
    const FixedKeys keys({{kBatchAllow, "y"}, {kBatchDeny, "n"}});
    const auto theme = TestTheme();
    std::vector<BatchItem> items(2);
    items[0].request.request_id = "i1";
    items[0].request.tool_name = "bash";
    items[1].request.request_id = "i2";
    items[1].request.tool_name = "bash";
    std::vector<BatchAnswer> answers;
    FakeKeys timing;
    timing.TypedElsewhere();   // it appears mid-sentence
    auto modal = MakePermissionBatchModal(
        std::move(items), &keys, Kit(), theme,
        [&](BatchReply reply) {
            for (auto& answer : reply.answers) answers.push_back(std::move(answer));
        },
        nullptr, nullptr, timing.timing);
    const std::string frame = Spaced(RenderFrame(modal, 100, 30));
    INFO(frame);
    CHECK(frame.find("y: allow  ·  n: deny") != std::string::npos);
    CHECK(frame.find("3: allow all") == std::string::npos);   // unbound: not listed
    // Prose that starts with the rebound key is typing too.
    for (const char* key : {"n", "o", "p", "e"}) {
        REQUIRE(SendEvent(modal, ftx::Event::Character(key)));
    }
    CHECK(answers.empty());
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));   // arms, on i1
    REQUIRE(SendEvent(modal, ftx::Event::Character("1")));   // the default, unbound: typing
    CHECK(answers.empty());
    REQUIRE(SendEvent(modal, ftx::Event::ArrowUp));
    REQUIRE(SendEvent(modal, ftx::Event::Character("n")));
    REQUIRE(answers.size() == 1);
    CHECK(answers[0].id == "i1");
    CHECK_FALSE(answers[0].allow);
    REQUIRE(SendEvent(modal, ftx::Event::Character("y")));   // the cursor moved on to i2
    REQUIRE(answers.size() == 2);
    CHECK(answers[1].id == "i2");
    CHECK(answers[1].allow);
}

TEST_CASE("approvals: a reply of neither shape fails closed; a refused send is retried in a new list",
          "[consent_prompts][unit][batch]") {
    for (const auto& malformed : {nlohmann::json::object(), nlohmann::json{{"answers", "x"}},
                                  nlohmann::json{{"open", 123}}, nlohmann::json{{"open", ""}}}) {
        BatchHarness h;
        INFO(malformed.dump());
        CHECK_FALSE(client::ApplyPermissionBatchReply(
            h.send, h.batch, plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED, malformed}));
        REQUIRE(h.sent.size() == 3);
        for (const auto& [id, answer] : h.sent) CHECK(answer.first == "deny");
    }
    // An open naming an item already answered asks nothing of anyone.
    {
        BatchHarness h;
        h.batch.answered.insert("s-c1/c1");
        CHECK_FALSE(client::ApplyPermissionBatchReply(
            h.send, h.batch,
            plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED, {{"open", "s-c1/c1"}}}));
        CHECK(h.sent.empty());
    }
    // The stream refuses: the item still waits, the batch asks to be rebuilt.
    BatchHarness h;
    h.send = [](const std::string&, const client::PendingPermission&, const plugins::PromptReply&) {
        return false;
    };
    CHECK(client::ApplyPermissionBatchReply(
        h.send, h.batch,
        plugins::PromptReply{v1::PROMPT_OUTCOME_ANSWERED,
                             {{"answers", {{{"id", "s-c1/c1"}, {"decision", "allow"}}}}}}));
    CHECK(h.batch.refused);
    CHECK(h.batch.answered.empty());
}

TEST_CASE("approvals: each child's item says where it sits; a deny carries no grant",
          "[consent_prompts][unit][batch]") {
    BatchHarness h;
    const auto frame = RenderFrame(h.modal, 100, 40);
    INFO(frame);
    CHECK(frame.find("in auth-refactor › find callers") != std::string::npos);
    CHECK(frame.find("in auth-refactor › read docs") != std::string::npos);
    REQUIRE(SendEvent(h.modal, ftx::Event::ArrowDown));        // arms; to c1
    REQUIRE(SendEvent(h.modal, ftx::Event::Character(" ")));   // tick its grant
    REQUIRE(SendEvent(h.modal, ftx::Event::Character('2')));   // but deny it
    CHECK(h.sent.at("c1").first == "deny");
    CHECK(h.sent.at("c1").second.empty());
    REQUIRE(h.replies.size() == 1);
    const auto& answer = h.replies.back().answer.at("answers").at(0);
    CHECK_FALSE(answer.contains("granted_keys"));
}

TEST_CASE("approvals: a malformed batch payload is refused whole, so core answers every item no",
          "[consent_prompts][unit][batch]") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    const auto make = [&](const nlohmann::json& payload) {
        return Renderer(registry, "permission_batch")
            .Make({.kind = "permission_batch", .payload = payload, .asker = ""}, theme,
                  [](plugins::PromptReply) {});
    };
    CHECK_THROWS(make(nlohmann::json::object()));
    CHECK_THROWS(make(nlohmann::json{{"items", nlohmann::json::object()}}));
    CHECK_THROWS(make(nlohmann::json{{"items", nlohmann::json::array()}}));
    CHECK_THROWS(make(nlohmann::json::parse(R"({"items":[{"tool_name":"bash"}]})")));   // no id
    CHECK(make(nlohmann::json::parse(R"({"items":[{"id":"s/1","tool_name":"bash"}]})")) != nullptr);
    // Through core: no modal, and the caller answers no.
    CHECK(client::MakeConsentModal(registry, "permission_batch", nlohmann::json::object(), "",
                                   theme, [](plugins::PromptReply) {}) == nullptr);
}

// ---------------------------------------------------------------------------
// The prompt layer (TabMaintenance::MaintainModals) over questions of the
// test's own: what a pass keeps, and what it rebuilds
// ---------------------------------------------------------------------------

namespace {

// A renderer for `kind` that cannot draw (its Make throws -- or, `at_render`,
// the modal it makes throws when drawn), counting how often it was asked to.
class ThrowingRenderer : public plugins::PromptRenderer {
public:
    ThrowingRenderer(std::string kind, int& makes, bool at_render = false)
        : kind_(std::move(kind)), makes_(makes), at_render_(at_render) {}
    std::string_view kind() const override { return kind_; }
    ftxui::Component Make(const plugins::PromptView&, const Theme&,
                          std::function<void(plugins::PromptReply)>) const override {
        ++makes_;
        if (at_render_) {
            return ftxui::Renderer([]() -> ftxui::Element { throw std::runtime_error("boom"); });
        }
        throw std::runtime_error("cannot draw");
    }

private:
    std::string kind_;
    int& makes_;
    bool at_render_;
};

// A plugin prompt kind that draws its question, for what waits behind.
class PlainPromptRenderer final : public plugins::PromptRenderer {
public:
    std::string_view kind() const override { return "plain"; }
    ftxui::Component Make(const plugins::PromptView&, const Theme&,
                          std::function<void(plugins::PromptReply)>) const override {
        return ftxui::Renderer([] { return ftxui::text("PLAIN-PROMPT"); });
    }
};

// The layer with no server behind it: every answer's send is refused (no
// stream), as a stalled one's is.
struct LayerHarness {
    // `broken`: a kind whose renderer cannot draw, counting its attempts
    // in `makes`.
    explicit LayerHarness(const std::string& broken = "", int* makes = nullptr,
                          bool at_render = false) {
        if (!broken.empty()) {
            registry.Register(std::make_unique<ThrowingRenderer>(broken, *makes, at_render));
        }
        registry.Register(std::make_unique<PlainPromptRenderer>());
        for (auto& renderer : MakeRenderers(&Kit(), nullptr, keys.timing)) {
            if (renderer->kind() == broken) continue;
            registry.Register(std::move(renderer));
        }
        layer = std::make_unique<client::TabMaintenance>(client::TabMaintenance::Dependencies{
            .app = app,
            .view_registry = views,
            .plugin_views = plugin_views,
            .plugin_modal_child = plugin_modal_child,
            .show_plugin_modal = show_plugin_modal,
            .drain_loop_work = {},
            .tab_ui = tab_ui,
            .theme = theme,
            .prompt_registry = registry,
            .permission_child = permission_child,
            .show_permission = show_permission,
            .confirmation_child = confirmation_child,
            .show_confirmation = show_confirmation,
            .prompt_child = prompt_child,
            .show_prompt = show_prompt,
            .make_chat_pane =
                [this](const std::string&) -> std::unique_ptr<plugins::ChatPane> {
                ++chat_makes;
                return nullptr;
            },
            .forget_view = {}});
    }

    std::string Shown() const {
        if (!show_permission || *permission_child == nullptr) return "";
        return RenderFrame(*permission_child, 100, 50);
    }
    // As the TUI's root does, the host notes a key before the prompt takes it.
    bool Send(const ftx::Event& event) {
        if (event != ftx::Event::Custom && !event.is_mouse()) keys.TypedElsewhere();
        return *permission_child != nullptr && (*permission_child)->OnEvent(event);
    }

    FakeKeys keys;
    client::AppState app{nullptr};
    plugins::ViewRegistry views;
    std::vector<plugins::PluginViewEntry> plugin_views;
    std::shared_ptr<ftx::Component> plugin_modal_child = std::make_shared<ftx::Component>();
    bool show_plugin_modal = false;
    std::map<std::string, client::TabUi> tab_ui;
    const Theme theme = TestTheme();
    plugins::PromptRendererRegistry registry;
    std::shared_ptr<ftx::Component> permission_child = std::make_shared<ftx::Component>();
    bool show_permission = false;
    std::shared_ptr<ftx::Component> confirmation_child = std::make_shared<ftx::Component>();
    bool show_confirmation = false;
    std::shared_ptr<ftx::Component> prompt_child = std::make_shared<ftx::Component>();
    bool show_prompt = false;
    std::unique_ptr<client::TabMaintenance> layer;
    int chat_makes = 0;
};

}  // namespace

TEST_CASE("a chat surface that cannot make a tab's pane is asked a bounded number of times",
          "[consent_prompts][unit][layer]") {
    // The frame asks for a missing pane on every render: a Make that threw
    // was called -- and logged -- at frame rate.
    LayerHarness h;
    client::TabUi ui;
    for (int i = 0; i < 10; ++i) h.layer->EnsureChatPane("tab", ui);
    CHECK(h.chat_makes == client::kMaxPluginThrows);
    CHECK(ui.chat == nullptr);
}

TEST_CASE("approvals: a prompt the user worked in is not rebuilt for its asker's name",
          "[consent_prompts][unit][layer]") {
    // A question built before its asker was known is rebuilt naming it.
    // Once the user has ticked a grant (or typed, or moved), that rebuild
    // threw what they did away for a name: what is asked is the same.
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");

    // Untouched: rebuilt naming it.
    auto fresh = UnitPermission("c1", "s-c1", "find callers", false, {offer});
    fresh.asker.clear();
    h.layer->MaintainModals({fresh});
    REQUIRE(h.Shown().find("from another session") != std::string::npos);
    fresh.asker = "research";
    h.layer->MaintainModals({fresh});
    CHECK(h.Shown().find("from research") != std::string::npos);

    // Touched: kept, the tick with it.
    auto worked = UnitPermission("c2", "s-c2", "read docs", false, {offer});
    worked.asker.clear();
    h.layer->MaintainModals({worked});
    const ftx::Component built = *h.permission_child;
    REQUIRE(h.Send(ftx::Event::ArrowUp));            // arms; onto the grant
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick it
    REQUIRE(h.Shown().find("[x] ") != std::string::npos);
    worked.asker = "research";
    h.layer->MaintainModals({worked});
    CHECK(*h.permission_child == built);
    CHECK(h.Shown().find("[x] ") != std::string::npos);
}

TEST_CASE("approvals: a lone prompt the user is in stays up when a second permission arrives",
          "[consent_prompts][unit][layer]") {
    // The second request turned the layer into a list: the prompt the user
    // had ticked a grant in was destroyed, and the list held back unshown.
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");
    const auto first = UnitPermission("c1", "s-c1", "read docs", false, {offer});
    h.layer->MaintainModals({first});
    const ftx::Component built = *h.permission_child;
    REQUIRE(h.Send(ftx::Event::ArrowUp));            // arms; onto the grant
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick it
    REQUIRE(h.Shown().find("[x] ") != std::string::npos);

    const auto second = UnitPermission("c2", "s-c2", "write docs", false, {offer});
    h.layer->MaintainModals({first, second});
    CHECK(*h.permission_child == built);
    CHECK(h.Shown().find("[x] ") != std::string::npos);
    CHECK(h.Shown().find("of 2 waiting") == std::string::npos);   // not a list

    // Answered, it goes; the one behind it is asked next.
    h.layer->MaintainModals({second});
    CHECK(*h.permission_child != built);
    CHECK(h.Shown().find("run c2") != std::string::npos);

    // Untouched, the two are one list, as before.
    LayerHarness fresh;
    fresh.layer->MaintainModals({first});
    fresh.layer->MaintainModals({first, second});
    CHECK(fresh.Shown().find("2 of 2 waiting") != std::string::npos);
}

TEST_CASE("approvals: a batch the user worked in is not rebuilt for an asker's name",
          "[consent_prompts][unit][layer][batch]") {
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false, {offer})};
    prompts[1].asker.clear();

    // Untouched: the same list, rebuilt naming it.
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("2 of 2 waiting") != std::string::npos);
    REQUIRE(h.Shown().find("from another session") != std::string::npos);
    prompts[1].asker = "research";
    h.layer->MaintainModals(prompts);
    CHECK(h.Shown().find("from research") != std::string::npos);

    // A third, unnamed: a new list. Worked in, a name keeps it, ticks and all.
    prompts.push_back(UnitPermission("c2", "s-c2", "read docs", false, {offer}));
    prompts[2].asker.clear();
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("3 of 3 waiting") != std::string::npos);
    const ftx::Component built = *h.permission_child;
    REQUIRE(h.Send(ftx::Event::ArrowDown));          // arms; onto c1
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick its grant
    REQUIRE(h.Shown().find("[x] ") != std::string::npos);
    prompts[2].asker = "research";
    h.layer->MaintainModals(prompts);
    CHECK(*h.permission_child == built);
    CHECK(h.Shown().find("[x] ") != std::string::npos);
}

TEST_CASE("approvals: a new request rebuilds a list the user is in still armed, cursor kept",
          "[consent_prompts][unit][layer][batch]") {
    LayerHarness h;
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false)};
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("2 of 2 waiting") != std::string::npos);
    REQUIRE(h.Send(ftx::Event::ArrowDown));   // arms; onto c1
    const ftx::Component first = *h.permission_child;

    // A third request: a new list -- which must not spend the user's next key
    // re-arming it, and must answer the item they were on.
    prompts.push_back(UnitPermission("c2", "s-c2", "read docs", false));
    h.layer->MaintainModals(prompts);
    REQUIRE(*h.permission_child != first);
    REQUIRE(h.Shown().find("3 of 3 waiting") != std::string::npos);
    REQUIRE(h.Send(ftx::Event::Character("1")));
    const std::string after = h.Shown();
    CHECK(after.find("2 of 3 waiting") != std::string::npos);
    // The mark is c1's: after r1's lines, before c2's.
    const auto mark = after.find("✓ ");
    REQUIRE(mark != std::string::npos);
    CHECK(mark > after.find("run r1"));
    CHECK(mark < after.find("run c2"));

    // A list nobody touched is rebuilt as any list is: while the user types
    // elsewhere, a digit is typing.
    LayerHarness fresh;
    std::vector<client::AppState::UnitPrompt> untouched = {
        UnitPermission("r1", "s-root", "", true), UnitPermission("c1", "s-c1", "find callers", false)};
    fresh.layer->MaintainModals(untouched);
    fresh.keys.TypedElsewhere();
    untouched.push_back(UnitPermission("c2", "s-c2", "read docs", false));
    fresh.layer->MaintainModals(untouched);
    REQUIRE(fresh.Send(ftx::Event::Character("1")));
    CHECK(fresh.Shown().find("3 of 3 waiting") != std::string::npos);

    // The item the cursor was on went (answered elsewhere): the new list
    // starts as any does, unarmed -- no key lands on what the user was not on.
    LayerHarness gone;
    std::vector<client::AppState::UnitPrompt> three = {
        UnitPermission("r1", "s-root", "", true), UnitPermission("c1", "s-c1", "find callers", false),
        UnitPermission("c2", "s-c2", "read docs", false)};
    gone.layer->MaintainModals(three);
    REQUIRE(gone.Send(ftx::Event::ArrowDown));   // arms; onto c1
    three.erase(three.begin() + 1);
    three.push_back(UnitPermission("c3", "s-c3", "write docs", false));
    gone.layer->MaintainModals(three);
    REQUIRE(gone.Shown().find("3 of 3 waiting") != std::string::npos);
    REQUIRE(gone.Send(ftx::Event::Character("1")));
    CHECK(gone.Shown().find("3 of 3 waiting") != std::string::npos);
}

TEST_CASE("approvals: a rebuild carries the old list's typing and arming as they are",
          "[consent_prompts][unit][layer][batch]") {
    // The rebuild that skips re-arming must not skip the rest of the rules:
    // text the user was typing for somewhere else stays swallowed, and a list
    // that came up unarmed (its cursor's item had gone) leaves an unarmed one.
    SECTION("typing") {
        LayerHarness h;
        std::vector<client::AppState::UnitPrompt> prompts = {
            UnitPermission("r1", "s-root", "", true),
            UnitPermission("c1", "s-c1", "find callers", false)};
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Send(ftx::Event::ArrowDown));        // arms; onto c1
        REQUIRE(h.Send(ftx::Event::Character("x")));   // text meant elsewhere
        prompts.push_back(UnitPermission("c2", "s-c2", "read docs", false));
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Shown().find("3 of 3 waiting") != std::string::npos);
        // Carried: the new list says so before any key reaches it.
        CHECK(h.Shown().find("typing went here") != std::string::npos);
        REQUIRE(h.Send(ftx::Event::Character("1")));   // still typing: answers nothing
        CHECK(h.Shown().find("3 of 3 waiting") != std::string::npos);
        REQUIRE(h.Send(ftx::Event::ArrowDown));        // navigation resumes answering
        REQUIRE(h.Send(ftx::Event::Character("1")));
        CHECK(h.Shown().find("2 of 3 waiting") != std::string::npos);
    }
    SECTION("an unarmed rebuild stays unarmed") {
        LayerHarness h;
        std::vector<client::AppState::UnitPrompt> prompts = {
            UnitPermission("r1", "s-root", "", true),
            UnitPermission("c1", "s-c1", "find callers", false),
            UnitPermission("c2", "s-c2", "read docs", false)};
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Send(ftx::Event::ArrowDown));   // arms; onto c1
        prompts.erase(prompts.begin() + 1);       // c1 answered elsewhere: unarmed
        prompts.push_back(UnitPermission("c3", "s-c3", "write docs", false));
        h.layer->MaintainModals(prompts);
        prompts.push_back(UnitPermission("c4", "s-c4", "list docs", false));
        h.layer->MaintainModals(prompts);         // no key between the two
        REQUIRE(h.Shown().find("4 of 4 waiting") != std::string::npos);
        REQUIRE(h.Send(ftx::Event::Character("1")));   // typing, on an unarmed list
        CHECK(h.Shown().find("4 of 4 waiting") != std::string::npos);
    }
}

TEST_CASE("approvals: one tab's list does not take another's cursor",
          "[consent_prompts][batch]") {
    // One renderer draws every tab's lists: the cursor a rebuild starts on
    // is its own list's, not the list drawn last.
    plugins::PromptRendererRegistry registry;
    const auto theme = TestTheme();
    const auto& renderer = Renderer(registry, "permission_batch");
    const auto make = [&](const std::vector<client::AppState::UnitPrompt>& prompts,
                          bool engaged) {
        return renderer.Make({.kind = "permission_batch",
                              .payload = client::PermissionBatchPayload(prompts, engaged),
                              .asker = ""},
                             theme, [](plugins::PromptReply) {});
    };
    const auto a1 = UnitPermission("a1", "s-a", "", true);
    const auto a2 = UnitPermission("a2", "s-a2", "find callers", false);
    const auto b1 = UnitPermission("b1", "s-b", "", true);
    const auto b2 = UnitPermission("b2", "s-b2", "read docs", false);
    const auto tab_a = make({a1, a2}, false);
    REQUIRE(tab_a->OnEvent(ftx::Event::ArrowDown));   // arms; onto a2
    const auto tab_b = make({b1, b2}, false);
    REQUIRE(tab_b->OnEvent(ftx::Event::ArrowDown));   // the other tab's list, onto b2
    const auto rebuilt = make({a1, a2, UnitPermission("a3", "s-a3", "write docs", false)}, true);
    REQUIRE(rebuilt->OnEvent(ftx::Event::Character("1")));
    const std::string after = RenderFrame(rebuilt, 100, 50);
    CHECK(after.find("2 of 3 waiting") != std::string::npos);
    const auto mark = after.find("✓ ");
    REQUIRE(mark != std::string::npos);
    CHECK(mark > after.find("run a1"));
    CHECK(mark < after.find("run a3"));
}

TEST_CASE("approvals: a rebuild keeps the ticks of the items still listed",
          "[consent_prompts][batch]") {
    // Ticks follow their items by id across a rebuild: one still listed
    // keeps its tick, a new one arrives unticked, a gone one's tick goes.
    plugins::PromptRendererRegistry registry;
    const auto theme = TestTheme();
    const auto& renderer = Renderer(registry, "permission_batch");
    std::vector<nlohmann::json> replies;
    const auto make = [&](const std::vector<client::AppState::UnitPrompt>& prompts,
                          bool engaged) {
        return renderer.Make({.kind = "permission_batch",
                              .payload = client::PermissionBatchPayload(prompts, engaged),
                              .asker = ""},
                             theme, [&replies](plugins::PromptReply reply) {
                                 replies.push_back(std::move(reply.answer));
                             });
    };
    const auto offered = [](const std::string& id) {
        return std::vector<v1::GrantOffer>{MakeGrant("bash:" + id, "/usr/bin/" + id + " *")};
    };
    const auto a1 = UnitPermission("a1", "s-a", "", true, offered("a1"));
    const auto a2 = UnitPermission("a2", "s-a2", "find callers", false, offered("a2"));
    const auto a3 = UnitPermission("a3", "s-a3", "read docs", false, offered("a3"));
    const auto a4 = UnitPermission("a4", "s-a4", "write docs", false, offered("a4"));
    // What the replies said of each item: its decision and the keys it sent.
    const auto answered = [&replies] {
        std::map<std::string, std::pair<std::string, std::vector<std::string>>> out;
        for (const auto& reply : replies) {
            for (const auto& answer : reply.at("answers")) {
                out[answer.at("id").get<std::string>()] = {
                    answer.at("decision").get<std::string>(),
                    answer.value("granted_keys", std::vector<std::string>{})};
            }
        }
        return out;
    };

    // The first list: a1 and a2 ticked, the cursor on a2.
    const auto first = make({a1, a2, a3}, false);
    REQUIRE(first->OnEvent(ftx::Event::ArrowUp));          // arms; on a1
    REQUIRE(first->OnEvent(ftx::Event::Character(" ")));   // tick a1
    REQUIRE(first->OnEvent(ftx::Event::ArrowDown));        // onto a2
    REQUIRE(first->OnEvent(ftx::Event::Character(" ")));   // tick a2

    SECTION("a new request joins: allow and deny act on the ticks as they were") {
        const auto rebuilt = make({a1, a2, a3, a4}, true);
        // Ticked items show their tick off the cursor too; the new one none.
        const std::string frame = RenderFrame(rebuilt, 100, 60);
        CHECK(frame.find("[x] allow /usr/bin/a1 *") != std::string::npos);
        CHECK(frame.find("[x] allow /usr/bin/a2 *") != std::string::npos);
        CHECK(frame.find("allow /usr/bin/a4 *") == std::string::npos);
        REQUIRE(rebuilt->OnEvent(ftx::Event::Character("2")));   // still armed, on a2: deny it
        REQUIRE(rebuilt->OnEvent(ftx::Event::Character("3")));   // allow the rest
        const auto out = answered();
        REQUIRE(out.size() == 4);
        CHECK(out.at(a2.key()) == std::pair<std::string, std::vector<std::string>>{"deny", {}});
        CHECK(out.at(a1.key()) ==
              std::pair<std::string, std::vector<std::string>>{"allow", {"bash:a1"}});
        CHECK(out.at(a3.key()) == std::pair<std::string, std::vector<std::string>>{"allow", {}});
        CHECK(out.at(a4.key()) == std::pair<std::string, std::vector<std::string>>{"allow", {}});
    }
    SECTION("a gone item's tick goes with it") {
        // a2 answered elsewhere, a4 new: a1's tick is kept.
        const auto without = make({a1, a3, a4}, true);
        // a2 listed again: the list that dropped it had no tick for it.
        const auto again = make({a1, a2, a3, a4}, true);
        REQUIRE(again->OnEvent(ftx::Event::ArrowUp));          // arms (the cursor's item went)
        REQUIRE(again->OnEvent(ftx::Event::Character("3")));   // allow all
        const auto out = answered();
        REQUIRE(out.size() == 4);
        CHECK(out.at(a1.key()).second == std::vector<std::string>{"bash:a1"});
        CHECK(out.at(a2.key()).second.empty());
        CHECK(out.at(a3.key()).second.empty());
        CHECK(out.at(a4.key()).second.empty());
    }
    SECTION("an item answered in the old list leaves no tick") {
        REQUIRE(first->OnEvent(ftx::Event::Character("1")));   // allow a2, its grant sent
        replies.clear();
        // a2 listed again: asked anew, unticked.
        const auto rebuilt = make({a1, a2, a3}, true);
        REQUIRE(rebuilt->OnEvent(ftx::Event::Character("3")));   // armed on a3, still listed
        const auto out = answered();
        REQUIRE(out.size() == 3);
        CHECK(out.at(a1.key()).second == std::vector<std::string>{"bash:a1"});
        CHECK(out.at(a2.key()).second.empty());
    }
    SECTION("a tick is not carried onto offers the user did not see") {
        auto changed = a1;
        std::get<client::PendingPermission>(changed.request).grants =
            offered("a1-other");
        const auto rebuilt = make({changed, a2, a3}, true);
        REQUIRE(rebuilt->OnEvent(ftx::Event::Character("3")));   // armed on a2, still listed
        const auto out = answered();
        REQUIRE(out.size() == 3);
        CHECK(out.at(a1.key()).second.empty());
        CHECK(out.at(a2.key()).second == std::vector<std::string>{"bash:a2"});
    }
}

TEST_CASE("approvals: a request joining a list keeps what the user ticked",
          "[consent_prompts][unit][layer][batch]") {
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true, {offer}),
        UnitPermission("c1", "s-c1", "find callers", false, {offer})};
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Send(ftx::Event::ArrowUp));            // arms; on r1
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick its grant
    REQUIRE(h.Send(ftx::Event::ArrowDown));          // onto c1, unticked
    SECTION("shown") {}
    // Another tab's prompt took the slot since: only its tab holds the list.
    SECTION("its slot since taken") { *h.permission_child = nullptr; }

    prompts.push_back(UnitPermission("c2", "s-c2", "read docs", false, {offer}));
    h.layer->MaintainModals(prompts);
    const std::string shown = h.Shown();
    REQUIRE(shown.find("3 of 3 waiting") != std::string::npos);
    // r1's tick shows off the cursor; c1 (the cursor's) stays unticked.
    const auto ticked = shown.find("[x] ");
    REQUIRE(ticked != std::string::npos);
    CHECK(ticked < shown.find("run c1"));
    CHECK(shown.find("[x] ", ticked + 1) == std::string::npos);
    CHECK(shown.find("[ ] ") > shown.find("run c1"));
}

TEST_CASE("approvals: ticks outlast a prompt shown between two lists; arming does not",
          "[consent_prompts][unit][layer][batch]") {
    // A single prompt between two lists took the user's keys meanwhile: the
    // next list starts unarmed, but what they ticked in the last one stays.
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true, {offer}),
        UnitPermission("c1", "s-c1", "find callers", false, {offer}),
        UnitPermission("c2", "s-c2", "read docs", false, {offer})};
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("3 of 3 waiting") != std::string::npos);
    REQUIRE(h.Send(ftx::Event::ArrowUp));            // arms; on r1
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick its grant
    REQUIRE(h.Send(ftx::Event::ArrowDown));          // onto c1

    SECTION("an opened item") {
        REQUIRE(h.Send(ftx::Event::Return));         // open c1
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Shown().find("waiting --") == std::string::npos);
        // A request joins while c1 is open; c1 is answered in its prompt.
        prompts.push_back(UnitPermission("c3", "s-c3", "write docs", false, {offer}));
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Shown().find("waiting --") == std::string::npos);
        prompts.erase(prompts.begin() + 1);
    }
    SECTION("an opened item answered as a request joins") {
        REQUIRE(h.Send(ftx::Event::Return));         // open c1
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Shown().find("waiting --") == std::string::npos);
        // Both before the next pass: the list stood all along, worked in.
        prompts.erase(prompts.begin() + 1);
        prompts.push_back(UnitPermission("c3", "s-c3", "write docs", false, {offer}));
    }
    SECTION("one item left alone") {
        // c1 and c2 answered elsewhere: r1 is asked on its own.
        prompts.resize(1);
        h.layer->MaintainModals(prompts);
        REQUIRE(h.Shown().find("waiting --") == std::string::npos);
        prompts.push_back(UnitPermission("c3", "s-c3", "write docs", false, {offer}));
    }

    h.layer->MaintainModals(prompts);
    const std::string shown = h.Shown();
    INFO(shown);
    const auto ticked = shown.find("[x] ");
    REQUIRE(ticked != std::string::npos);
    CHECK(ticked < shown.find("run c3"));
    CHECK(shown.find("[x] ", ticked + 1) == std::string::npos);
    // Unarmed: a digit is typing, answering nothing.
    const std::string count = prompts.size() == 3 ? "3 of 3 waiting" : "2 of 2 waiting";
    REQUIRE(shown.find(count) != std::string::npos);
    REQUIRE(h.Send(ftx::Event::Character("1")));
    CHECK(h.Shown().find(count) != std::string::npos);
}

TEST_CASE("approvals: a list back from an opened item keeps its ticks, not its arming",
          "[consent_prompts][unit][layer][batch]") {
    LayerHarness h;
    const auto offer = MakeGrant("bash:/usr/bin/rg", "/usr/bin/rg *");
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true, {offer}),
        UnitPermission("c1", "s-c1", "find callers", false, {offer}),
        UnitPermission("c2", "s-c2", "read docs", false, {offer})};
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Send(ftx::Event::ArrowUp));            // arms; on r1
    REQUIRE(h.Send(ftx::Event::Character(" ")));     // tick its grant
    REQUIRE(h.Send(ftx::Event::ArrowDown));          // onto c1
    REQUIRE(h.Send(ftx::Event::Return));             // open it
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("waiting --") == std::string::npos);
    // c1 answered in its own prompt: the list is back, nothing new in it.
    prompts.erase(prompts.begin() + 1);
    h.layer->MaintainModals(prompts);
    const std::string shown = h.Shown();
    INFO(shown);
    const auto ticked = shown.find("[x] ");
    REQUIRE(ticked != std::string::npos);
    CHECK(ticked < shown.find("run c2"));
    REQUIRE(shown.find("2 of 2 waiting") != std::string::npos);
    REQUIRE(h.Send(ftx::Event::Character("1")));     // unarmed: typing
    CHECK(h.Shown().find("2 of 2 waiting") != std::string::npos);
}

TEST_CASE("approvals: a batch no renderer could draw is denied once",
          "[consent_prompts][unit][layer][batch]") {
    // Its items are denied at once. A send the stream refused marked the
    // batch refused, which unmade it: the next pass built it again, and the
    // renderer failing again denied every item again -- on every pass. A
    // new request did the same to the items still waiting.
    int makes = 0;
    LayerHarness h("permission_batch", &makes);
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false)};
    prompts[0].arrival = 1;
    prompts[1].arrival = 2;
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 1);
    CHECK_FALSE(h.layer->RerunDue());
    CHECK(h.Shown().empty());

    // A new request: asked on its own, the denied ones not again.
    prompts.push_back(UnitPermission("c2", "s-c2", "read docs", false));
    prompts[2].arrival = 3;
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 1);
    const std::string frame = h.Shown();
    INFO(frame);
    CHECK(frame.find("run c2") != std::string::npos);
    CHECK(frame.find("waiting --") == std::string::npos);

    // The same request arriving again (a replay after a reattach) is a new
    // question: asked, so denied again -- once.
    prompts.erase(prompts.begin());
    prompts.push_back(UnitPermission("r1", "s-root", "", /*shown=*/true));
    prompts.back().arrival = 4;
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 2);

    // The reply's own rule: a failed batch answers each item once, whatever
    // the stream said.
    BatchHarness batch;
    batch.batch.failed = true;
    batch.send = [](const std::string&, const client::PendingPermission&,
                    const plugins::PromptReply&) { return false; };
    CHECK_FALSE(client::ApplyPermissionBatchReply(
        batch.send, batch.batch, plugins::PromptReply{v1::PROMPT_OUTCOME_UNAVAILABLE, nullptr}));
    CHECK_FALSE(batch.batch.refused);
    CHECK(batch.batch.answered.size() == 3);
}

TEST_CASE("approvals: an opened item no prompt could be drawn for holds no other question back",
          "[consent_prompts][unit][layer][batch]") {
    // Opened from the list, its own prompt could not be drawn: answered no
    // at once, and -- the send refused -- still waiting. The layer showed
    // the opened item first on every pass: nothing at all, the list behind
    // it never again.
    int makes = 0;
    LayerHarness h("permission", &makes);
    const std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false),
        UnitPermission("c2", "s-c2", "read docs", false)};
    h.layer->MaintainModals(prompts);
    REQUIRE(h.Shown().find("3 of 3 waiting") != std::string::npos);
    REQUIRE(h.Send(ftx::Event::ArrowDown));   // arms; onto c1
    REQUIRE(h.Send(ftx::Event::Return));      // open it
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 1);
    const std::string frame = h.Shown();
    INFO(frame);
    CHECK(frame.find("waiting --") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Review-fix regressions
// ---------------------------------------------------------------------------

TEST_CASE("permission modal: a click before the first frame hits no row",
          "[consent_prompts][regression]") {
    // ftxui::Box{} is the cell (0,0): an unrendered row's hit box took a
    // click in the screen's corner as a click on it.
    const auto theme = TestTheme();
    GrantToggles toggles;
    const auto request = MakePermissionRequest();
    std::optional<PermissionVerdict> answered;
    auto modal = MakePermissionModal(request, toggles, Kit(), theme,
                                     [&](PermissionVerdict verdict) { answered = verdict; });
    ftx::Mouse click;
    click.button = ftx::Mouse::Left;
    click.motion = ftx::Mouse::Pressed;
    click.x = 0;
    click.y = 0;
    CHECK_FALSE(SendEvent(modal, ftx::Event::Mouse("", click)));
    CHECK_FALSE(answered.has_value());
    CHECK(toggles.GrantedKeys(request).empty());
}

TEST_CASE("confirmation modal: Ctrl+C and an Escape that answers nothing do not arm it",
          "[consent_prompts][regression]") {
    // Either armed the modal, and the next Enter confirmed the focused --
    // first, often destructive -- option at once.
    const auto theme = TestTheme();
    PendingConfirmation request;
    request.title = "clear the conversation?";
    request.options = {"Yes", "No"};
    for (const auto& key : {ftx::Event::CtrlC, ftx::Event::Escape}) {
        std::vector<std::string> answers;
        auto modal = MakeConfirmationModal(
            request, Kit(), theme, [&](const std::string& chosen) { answers.push_back(chosen); });
        CHECK_FALSE(SendEvent(modal, key));
        REQUIRE(SendEvent(modal, ftx::Event::Return));   // only arms
        CHECK(answers.empty());
    }
}

TEST_CASE("consent prompts: a confirmation with no options is refused, not left unanswerable",
          "[consent_prompts][regression]") {
    plugins::PromptRendererRegistry registry;
    const Theme theme = TestTheme();
    const auto make = [&](const char* payload) {
        return Renderer(registry, "confirmation")
            .Make({.kind = "confirmation", .payload = nlohmann::json::parse(payload)}, theme,
                  [](plugins::PromptReply) {});
    };
    CHECK_THROWS(make(R"({"title":"t","options":[]})"));
    CHECK_THROWS(make(R"({"title":"t"})"));
    CHECK_THROWS(make(R"({"title":"t","options":[1,2]})"));
    CHECK(make(R"({"title":"t","options":["ok"]})") != nullptr);
    // A mistyped array is refused, not read as the options it spells.
    CHECK_THROWS(make(R"({"title":"t","options":"ok"})"));
    CHECK_THROWS(make(R"({"title":"t","options":{"a":"ok"}})"));
    const auto permission = [&](const char* payload) {
        return Renderer(registry, "permission")
            .Make({.kind = "permission", .payload = nlohmann::json::parse(payload)}, theme,
                  [](plugins::PromptReply) {});
    };
    CHECK_THROWS(permission(R"({"tool_name":"bash","grants":{"key":"k","label":"l"}})"));
    CHECK(permission(R"({"tool_name":"bash","grants":[]})") != nullptr);
}

// The lower-bound sentence, in both places it is drawn: an allow covers what
// the command actually runs, not only the text the prompt could show.
TEST_CASE("an incomplete disclosure says the allow covers what actually runs",
          "[consent_prompts]") {
    const auto theme = TestTheme();
    // Both halves: the modal is narrower than the sentence, which wraps.
    const auto says_it = [](const std::string& frame) {
        INFO(frame);
        CHECK(frame.find("Allowing it allows") != std::string::npos);
        CHECK(frame.find("actually runs, not just this text.") != std::string::npos);
        CHECK(frame.find("grants this tool") == std::string::npos);
    };
    GrantToggles toggles;
    auto full = MakePermissionModal(MakePermissionRequest(), toggles, Kit(), theme,
                                    [](PermissionVerdict) {});
    says_it(RenderFrame(full, 200, 40));

    BatchItem item;
    item.request = MakePermissionRequest();
    auto batch = MakePermissionBatchModal({item}, nullptr, Kit(), theme, [](BatchReply) {});
    says_it(RenderFrame(batch, 200, 40));

    // A complete one has nothing it could not show: no note.
    auto complete = MakePermissionRequest();
    complete.complete = true;
    auto plain = MakePermissionModal(complete, toggles, Kit(), theme, [](PermissionVerdict) {});
    CHECK(RenderFrame(plain, 200, 40).find("Allowing it allows") == std::string::npos);
    BatchItem complete_item;
    complete_item.request = complete;
    auto plain_batch =
        MakePermissionBatchModal({complete_item}, nullptr, Kit(), theme, [](BatchReply) {});
    CHECK(RenderFrame(plain_batch, 200, 40).find("Allowing it allows") == std::string::npos);
}

TEST_CASE("approvals: one long preview line is cut like a tall preview",
          "[consent_prompts][regression]") {
    const auto theme = TestTheme();
    BatchItem item;
    item.request.request_id = "s/1";
    item.request.tool_name = "write";
    item.request.summary = "write min.js";
    item.request.complete = true;
    std::string line;
    for (int k = 0; k < 1000; ++k) line += "word ";
    item.request.preview = line;
    auto modal = MakePermissionBatchModal({item}, nullptr, Kit(), theme, [](BatchReply) {});
    const auto frame = RenderFrame(modal, 100, 60);
    CHECK(frame.find("the rest in its own prompt") != std::string::npos);
}

namespace {

client::AppState::UnitPrompt UnitPluginPrompt(const std::string& id, const std::string& kind) {
    client::AppState::UnitPrompt prompt;
    prompt.session_id = "s-root";
    prompt.asker = "build";
    prompt.path = {{"s-root", "auth-refactor"}};
    prompt.shown = true;
    prompt.request = client::PendingPluginPrompt{.request_id = id, .kind = kind, .payload = {}};
    return prompt;
}

// A plugin prompt whose component throws when drawn.
class ExplodingRenderer final : public plugins::PromptRenderer {
public:
    std::string_view kind() const override { return "explode"; }
    ftxui::Component Make(const plugins::PromptView&, const Theme&,
                          std::function<void(plugins::PromptReply)>) const override {
        return ftxui::Renderer([]() -> ftxui::Element { throw std::runtime_error("boom"); });
    }
};

}  // namespace

TEST_CASE("approvals: a lone question none could draw holds the ones behind it back no longer",
          "[consent_prompts][unit][layer]") {
    // The oldest question had no renderer: answered no at once, the send
    // refused (no server), still waiting -- and as the head it was shown
    // (nothing) on every pass, the permission behind it never.
    LayerHarness h;
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPluginPrompt("p1", "no-such-kind"), UnitPermission("r1", "s-root", "", true)};
    prompts[0].arrival = 1;
    prompts[1].arrival = 2;
    for (int pass = 0; pass < 2; ++pass) h.layer->MaintainModals(prompts);
    const std::string frame = h.Shown();
    INFO(frame);
    CHECK(frame.find("run r1") != std::string::npos);
}

TEST_CASE("approvals: a prompt whose modal faulted is settled, and the next question shown",
          "[consent_prompts][unit][layer]") {
    // Faulted, it answered no once and drew nothing; with the answer refused
    // it stayed the head, an empty modal up, and nothing behind it showed.
    LayerHarness h;
    h.registry.Register(std::make_unique<ExplodingRenderer>());
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPluginPrompt("p1", "explode"), UnitPermission("r1", "s-root", "", true)};
    prompts[0].arrival = 1;
    prompts[1].arrival = 2;
    h.layer->MaintainModals(prompts);
    REQUIRE(*h.prompt_child != nullptr);
    (void)RenderFrame(*h.prompt_child, 100, 50);   // the draw that throws
    CHECK(h.layer->RerunDue());
    h.layer->MaintainModals(prompts);
    const std::string frame = h.Shown();
    INFO(frame);
    CHECK(frame.find("run r1") != std::string::npos);
    CHECK_FALSE(h.show_prompt);
}

TEST_CASE("approvals: the same request asked again is a new question, to a modal and a list",
          "[consent_prompts][unit]") {
    // Keyed without the arrival, a replay (a reattach re-asking the same id)
    // kept the modal whose answer was already sent, and a list that answered
    // the old question took the new one as answered.
    auto first = UnitPermission("r1", "s-root", "", /*shown=*/true);
    first.arrival = 1;
    auto replay = first;
    replay.arrival = 2;
    CHECK(client::PromptRevealKey(replay) != client::PromptRevealKey(first));
    CHECK(client::PromptUiKey(replay) != client::PromptUiKey(first));

    auto other = UnitPermission("c1", "s-c1", "find callers", /*shown=*/false);
    other.arrival = 1;
    client::PermissionBatch batch;
    batch.items.emplace(first.key(), first);
    batch.items.emplace(other.key(), other);
    CHECK(client::PermissionBatchStands(batch, {first, other}));
    CHECK_FALSE(client::PermissionBatchStands(batch, {replay, other}));
}

TEST_CASE("approvals: a replayed single question gets a modal of its own", "[consent_prompts][unit][layer]") {
    LayerHarness h;
    auto prompt = UnitPermission("r1", "s-root", "", /*shown=*/true);
    prompt.arrival = 1;
    h.layer->MaintainModals({prompt});
    const ftx::Component built = *h.permission_child;
    REQUIRE(built != nullptr);
    prompt.arrival = 2;   // asked again (a reattach's replay)
    h.layer->MaintainModals({prompt});
    CHECK(*h.permission_child != built);
}

TEST_CASE("approvals: a failed batch holds back no question behind it", "[consent_prompts][unit][layer][batch]") {
    // Never drawn, its items were denied once and the stream refused the
    // answers: the batch stood, unshown, and the question behind it waited
    // for ever.
    int makes = 0;
    LayerHarness h("permission_batch", &makes);
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false), UnitPluginPrompt("p1", "plain")};
    for (std::size_t i = 0; i < prompts.size(); ++i) prompts[i].arrival = i + 1;
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 1);
    REQUIRE(*h.prompt_child != nullptr);
    CHECK(h.show_prompt);
    CHECK(RenderFrame(*h.prompt_child, 100, 20).find("PLAIN-PROMPT") != std::string::npos);
}

TEST_CASE("approvals: a batch that faults when drawn is denied once, then out of the way",
          "[consent_prompts][unit][layer][batch]") {
    // The fault answered every item no, the stream refused, the batch was
    // rebuilt around the same renderer -- denying everything again on every
    // pass, an empty modal up in front of the rest.
    int makes = 0;
    LayerHarness h("permission_batch", &makes, /*at_render=*/true);
    std::vector<client::AppState::UnitPrompt> prompts = {
        UnitPermission("r1", "s-root", "", /*shown=*/true),
        UnitPermission("c1", "s-c1", "find callers", false), UnitPluginPrompt("p1", "plain")};
    for (std::size_t i = 0; i < prompts.size(); ++i) prompts[i].arrival = i + 1;
    h.layer->MaintainModals(prompts);
    REQUIRE(*h.permission_child != nullptr);
    (void)RenderFrame(*h.permission_child, 100, 50);   // the draw that throws
    CHECK(h.layer->RerunDue());
    for (int pass = 0; pass < 3; ++pass) h.layer->MaintainModals(prompts);
    CHECK(makes == 1);
    CHECK_FALSE(h.show_permission);
    REQUIRE(*h.prompt_child != nullptr);
    CHECK(RenderFrame(*h.prompt_child, 100, 20).find("PLAIN-PROMPT") != std::string::npos);
}

// ---------------------------------------------------------------------------
// The typing guard's config and its timing in the TUI
// ---------------------------------------------------------------------------

TEST_CASE("consent prompts: typing_guard_ms is read strictly and bounded",
          "[consent_prompts][config]") {
    using nlohmann::json;
    CHECK(ParseConsentConfig(json::object()).typing_guard == kDefaultTypingGuard);
    CHECK(ParseConsentConfig({{"typing_guard_ms", 0}}).typing_guard == milliseconds(0));
    CHECK(ParseConsentConfig({{"typing_guard_ms", 250}}).typing_guard == milliseconds(250));
    CHECK(ParseConsentConfig({{"typing_guard_ms", kMaxTypingGuard.count()}}).typing_guard ==
          kMaxTypingGuard);
    CHECK(ParseConsentConfig({{"// why", "comments are fine"}}).typing_guard ==
          kDefaultTypingGuard);
    for (const json& bad : {json{{"typing_guard_ms", -1}},
                            json{{"typing_guard_ms", kMaxTypingGuard.count() + 1}},
                            json{{"typing_guard_ms", "600"}}, json{{"typing_guard_ms", 600.5}},
                            json{{"typing_guard", 600}}}) {
        INFO(bad.dump());
        std::string error;
        try {
            ParseConsentConfig(bad);
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        // Named by file and field, like every bundled plugin's.
        CHECK(error.find("client-plugins.d/consent-prompts.json") != std::string::npos);
        CHECK(error.find("typing_guard") != std::string::npos);
    }
}

TEST_CASE("consent prompts: the TUI's timing reads the host's last key and books its frames",
          "[consent_prompts][config]") {
    class KeyUi final : public plugins::HostUi {
    public:
        void RequestRedraw() override {}
        void RequestRedrawAfter(milliseconds delay) override { booked.push_back(delay); }
        void ShowView(const std::string&) override {}
        void CloseView(const std::string&) override {}
        void SetPanelVisible(const std::string&, bool) override {}
        void FocusPanel(const std::string&) override {}
        std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
        std::vector<client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
        std::vector<std::string> ThemeNames() const override { return {}; }
        std::optional<KeyClock::time_point> LastKeyAt() const override { return last_key; }
        std::optional<KeyClock::time_point> last_key;
        std::vector<milliseconds> booked;
    };
    KeyUi ui;
    ui.last_key = KeyClock::time_point{} + std::chrono::hours(2);
    const auto timing = HostTiming(ConsentConfig{.typing_guard = milliseconds(900)}, &ui);
    CHECK(timing->quiet == milliseconds(900));
    REQUIRE(timing->last_key);
    CHECK(timing->last_key() == ui.last_key);
    REQUIRE(timing->redraw_after);
    timing->redraw_after(milliseconds(42));
    CHECK(ui.booked == std::vector<milliseconds>{milliseconds(42)});

    // No ui seam: the guard sees its own keys only.
    const auto alone = HostTiming(ConsentConfig{}, nullptr);
    CHECK(alone->quiet == kDefaultTypingGuard);
    CHECK_FALSE(alone->last_key);
    CHECK_FALSE(alone->redraw_after);
}
