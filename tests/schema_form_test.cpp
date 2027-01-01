// The schema form (client core: schema_form_model.hpp, schema_form.hpp), the
// plugin modal host's Escape handoff to it, and config-view's feed over the
// `plugins` endpoint.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>

#include "config_view.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "widget_kit_fixture.hpp"
#include "minimal/client/view/modal_host.hpp"
#include "schema_form.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/schema_form_model.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace minimal;
using nlohmann::json;
using namespace std::chrono_literals;

namespace {

// A `describe` answer: two top-level fields, a group of two, one secret.
const json kDescribe = json::parse(R"({
  "name": "sample", "file": "plugins.d/sample.json",
  "schema": {"file": "plugins.d/sample.json", "fields": [
    {"path": "enabled", "type": "boolean", "default": true, "apply": "restart",
     "doc": "Turns it on."},
    {"path": "mode", "type": "enum", "choices": ["fast", "slow", "off"], "default": "fast",
     "apply": "restart"},
    {"path": "net.timeout_ms", "type": "integer", "default": 1000, "minimum": 1,
     "apply": "live", "doc": "How long."},
    {"path": "net.api_key", "type": "string", "default": "", "secret": true,
     "apply": "restart"}
  ]},
  "config": {"mode": "slow", "net": {"api_key": "sk-literal"}},
  "pending": ["mode"]
})");

// A form's state at generation 1, with no edit in flight.
client::SchemaFormState FormState(std::string title, json describe, std::string status = "") {
    client::SchemaFormState state;
    state.title = std::move(title);
    state.describe = std::move(describe);
    state.status = std::move(status);
    state.generation = 1;
    return state;
}

client::Theme TestTheme() {
    return client::Theme::Parse(R"({"name":"test","colors":{}})", client::ColorDepth::Truecolor);
}

}  // namespace

TEST_CASE("form rows: top-level fields first, then groups; set, default, pending, masked",
          "[schema_form]") {
    const auto rows = client::BuildFormRows(kDescribe);
    REQUIRE(rows.size() == 5);
    CHECK(rows[0].path == "enabled");
    CHECK_FALSE(rows[0].overridden);
    CHECK(rows[0].shown == "true");
    CHECK(rows[1].path == "mode");
    CHECK(rows[1].overridden);
    CHECK(rows[1].pending);
    CHECK(rows[1].shown == "slow");
    CHECK(rows[2].header);
    CHECK(rows[2].label == "net");
    CHECK(rows[3].label == "timeout_ms");
    CHECK(rows[3].live);
    CHECK(rows[4].shown == "\"****\"");  // a secret's literal never shows

    CHECK(client::ActionFor(rows[0]) == client::FormAction::kToggle);
    CHECK(client::NextValueText(rows[0]) == "false");
    CHECK(client::ActionFor(rows[1]) == client::FormAction::kCycle);
    CHECK(client::NextValueText(rows[1]) == "off");  // slow -> off
    CHECK(client::ActionFor(rows[3]) == client::FormAction::kEdit);
    CHECK(client::EditText(rows[3]) == "1000");
    CHECK(client::EditText(rows[4]).empty());  // nor is it put back in the editor

    // With a chooser on offer, an enum and a formatted field are handed to it.
    CHECK(client::ActionFor(rows[1], /*can_pick=*/true) == client::FormAction::kPick);
    CHECK(client::ActionFor(rows[0], /*can_pick=*/true) == client::FormAction::kToggle);
    CHECK(client::ActionFor(rows[3], /*can_pick=*/true) == client::FormAction::kEdit);
    client::FormRow model = rows[3];
    model.type = "string";
    model.field["format"] = "model_ref";
    CHECK(client::ActionFor(model, /*can_pick=*/true) == client::FormAction::kPick);
    CHECK(client::ActionFor(model) == client::FormAction::kEdit);

    CHECK(client::NextFieldRow(rows, 1, +1) == 3);  // the header is skipped
    CHECK(client::NextFieldRow(rows, 3, -1) == 1);
    CHECK(client::NextFieldRow(rows, 0, -1) == 0);
}

TEST_CASE("form rows: a schema that is not an object has no rows, and does not throw",
          "[schema_form]") {
    json describe = kDescribe;
    describe["schema"] = json::array();
    std::vector<client::FormRow> rows;
    CHECK_NOTHROW(rows = client::BuildFormRows(describe));
    CHECK(rows.empty());
}

TEST_CASE("form rows: a malformed field is left out on its own; the rest still build",
          "[schema_form]") {
    // fields entries of another shape, a key of the wrong type, findings that
    // are not objects: json::value()/get() threw type_error out of the form.
    const nlohmann::json describe = {
        {"schema",
         {{"fields",
           {"not an object",
            {{"path", 7}, {"type", "string"}},
            {{"path", "ok"}, {"type", "string"}, {"default", "x"}},
            {{"path", "list"}, {"type", "object_list"}, {"items", nlohmann::json::array()}}}}}},
        {"config", {{"list", {{{"a", 1}}}}}},
        {"pending", "not a list"},
        {"unused", {{"ok", 3}}},
        {"checks", {{"results", {"not a finding"}}}}};
    std::vector<minimal::client::FormRow> rows;
    REQUIRE_NOTHROW(rows = minimal::client::BuildFormRows(describe));
    const auto ok = std::find_if(rows.begin(), rows.end(),
                                 [](const auto& row) { return row.path == "ok"; });
    REQUIRE(ok != rows.end());
    CHECK(ok->shown == "x");
    CHECK(std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.path == "list"; }));

    // A finding whose members are of the wrong type: value() threw, and the
    // field it named was dropped with it; the header's summary threw too.
    nlohmann::json bad = describe;
    bad["checks"] = {{"state", "done"},
                     {"results",
                      {{{"path", "ok"}, {"level", 3}, {"message", "m"}},
                       {{"path", "ok"}, {"level", "warning"}, {"message", false}},
                       {{"path", 9}, {"level", "error"}}}}};
    REQUIRE_NOTHROW(rows = minimal::client::BuildFormRows(bad));
    const auto still = std::find_if(rows.begin(), rows.end(),
                                    [](const auto& row) { return row.path == "ok"; });
    REQUIRE(still != rows.end());
    CHECK(still->check_level == "warning");
    CHECK(minimal::client::CheckSummary(bad) == "checks: 1 error, 1 warning");
    REQUIRE_NOTHROW(minimal::client::ChecksUnder(bad.at("checks"), "list[0]."));
}

TEST_CASE("form rows carry why a field is unused, and the form says it", "[schema_form]") {
    json describe = kDescribe;
    describe["unused"] = {{"net.api_key", "mode is slow"}};
    const auto rows = client::BuildFormRows(describe);
    CHECK(rows[4].unused == "mode is slow");
    CHECK(rows[3].unused.empty());

    client::SchemaFormState state = FormState("t", describe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    std::string frame = minimal::testing::RenderFrame(form, 100, 24);
    CHECK(frame.find("not used") != std::string::npos);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    frame = minimal::testing::RenderFrame(form, 100, 24);
    CHECK(frame.find("Not used while mode is slow.") != std::string::npos);
}

TEST_CASE("the form: toggle, cycle, edit, reset; the editor claims Escape", "[schema_form]") {
    std::vector<std::pair<std::string, std::string>> sets;
    std::vector<std::string> unsets;
    bool back = false;
    client::SchemaFormState state = FormState("plugins.d/sample.json", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) { sets.emplace_back(p, t); },
         .on_unset = [&](const std::string& p) { unsets.push_back(p); },
         .on_back = [&] { back = true; }},
        theme);
    const auto* aware = dynamic_cast<const client::EscapeAware*>(form.get());
    REQUIRE(aware != nullptr);

    const std::string frame = minimal::testing::RenderFrame(form, 100, 24);
    CHECK(frame.find("timeout_ms") != std::string::npos);
    CHECK(frame.find("restart pending") != std::string::npos);
    CHECK(frame.find("Turns it on.") != std::string::npos);  // the first row's doc

    minimal::testing::SendEvent(form, ftxui::Event::Return);  // enabled: toggle
    REQUIRE(sets.size() == 1);
    CHECK(sets[0] == std::pair<std::string, std::string>{"enabled", "false"});

    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);  // mode
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(unsets == std::vector<std::string>{"mode"});

    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);  // over the header: timeout_ms
    minimal::testing::SendEvent(form, ftxui::Event::Return);     // opens the editor at "1000"
    CHECK(aware->WantsEscape());
    minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    minimal::testing::SendEvent(form, ftxui::Event::Character('5'));
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    REQUIRE(sets.size() == 2);
    CHECK(sets[1] == std::pair<std::string, std::string>{"net.timeout_ms", "1005"});

    minimal::testing::SendEvent(form, ftxui::Event::Return);  // editor again
    minimal::testing::SendEvent(form, ftxui::Event::Escape);  // cancelled: nothing sent
    CHECK(sets.size() == 2);
    CHECK_FALSE(back);   // the editor's Escape only closed the editor

    minimal::testing::SendEvent(form, ftxui::Event::ArrowLeft);
    CHECK(back);
}

TEST_CASE("Enter on an untouched secret does not erase it", "[schema_form][regression]") {
    // The bug: the editor starts a secret empty (its literal is never put
    // back on screen), so Enter without typing saved "" over the stored key.
    const auto rows = client::BuildFormRows(kDescribe);
    CHECK_FALSE(client::SubmitSaves(rows[4], ""));
    CHECK(client::SubmitSaves(rows[4], "sk-new"));
    CHECK(client::SubmitSaves(rows[3], ""));  // a non-secret's empty text is a value

    std::vector<std::pair<std::string, std::string>> sets;
    client::SchemaFormState state = FormState("plugins.d/sample.json", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) { sets.emplace_back(p, t); }},
        theme);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::Return);  // net.api_key: the editor, empty
    minimal::testing::SendEvent(form, ftxui::Event::Return);  // nothing typed
    CHECK(sets.empty());
    const auto* aware = dynamic_cast<const client::EscapeAware*>(form.get());
    REQUIRE(aware != nullptr);
    CHECK_FALSE(aware->WantsEscape());  // the editor closed all the same
}

TEST_CASE("the selected field's details and the status stay on screen below a long list",
          "[schema_form][regression]") {
    // The bug: details and status were rows of the scrolling body, below
    // every field -- on a long form the outcome of an edit near the top was
    // scrolled out of sight.
    json describe = kDescribe;
    for (int i = 0; i < 40; ++i) {
        describe["schema"]["fields"].push_back(
            {{"path", "extra_" + std::to_string(i)}, {"type", "integer"}, {"default", i},
             {"apply", "live"}});
    }
    client::SchemaFormState state = FormState("t", describe, "enabled saved -- the outcome");
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    const std::string frame = minimal::testing::RenderFrame(form, 100, 24);
    CHECK(frame.find("enabled saved -- the outcome") != std::string::npos);
    CHECK(frame.find("Turns it on.") != std::string::npos);
    CHECK(frame.find("esc: close") != std::string::npos);  // the hints too
}

TEST_CASE("while an edit is in flight the form takes no edit keys", "[schema_form][regression]") {
    // The bug: a toggle computes its value from the last answer; two quick
    // presses before the refetch sent the same value twice -- the second
    // press did nothing.
    std::vector<std::pair<std::string, std::string>> sets;
    std::vector<std::string> unsets;
    client::SchemaFormState state = FormState("t", kDescribe);
    state.busy = true;
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) { sets.emplace_back(p, t); },
         .on_unset = [&](const std::string& p) { unsets.push_back(p); }},
        theme);
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character(' '));
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(sets.empty());
    CHECK(unsets.empty());
    CHECK(minimal::testing::RenderFrame(form, 100, 24).find("saving...") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);  // moving is fine
    minimal::testing::SendEvent(form, ftxui::Event::ArrowUp);

    state.busy = false;
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    CHECK(sets.size() == 1);
}

TEST_CASE("a secret is typed masked", "[schema_form][regression]") {
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::Return);  // net.api_key: the editor
    for (const char c : std::string("sk-typed")) {
        minimal::testing::SendEvent(form, ftxui::Event::Character(c));
    }
    const std::string frame = minimal::testing::RenderFrame(form, 100, 24);
    CHECK(frame.find("sk-typed") == std::string::npos);
    CHECK(frame.find("empty keeps the current key") != std::string::npos);

    // A plain field's editor shows its text.
    minimal::testing::SendEvent(form, ftxui::Event::Escape);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowUp);  // net.timeout_ms
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character('7'));
    CHECK(minimal::testing::RenderFrame(form, 100, 24).find("10007") != std::string::npos);
}

TEST_CASE("resetting a set secret takes a second d", "[schema_form][regression]") {
    // The bug: one keystroke erased the configured key.
    std::vector<std::string> unsets;
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, {.on_unset = [&](const std::string& p) { unsets.push_back(p); }},
        theme);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(unsets.empty());
    CHECK(minimal::testing::RenderFrame(form, 100, 24).find("d again") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowUp);    // any other key calls it off
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(unsets.empty());
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(unsets == std::vector<std::string>{"net.api_key"});

    minimal::testing::SendEvent(form, ftxui::Event::ArrowUp);  // a plain field: one d
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(unsets.size() == 2);
}

TEST_CASE("a refused edit reopens the editor with what was typed", "[schema_form][regression]") {
    // The bug: the editor closed on Enter, before the answer; a refusal lost
    // the text.
    std::vector<std::pair<std::string, std::string>> sets;
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) { sets.emplace_back(p, t); }},
        theme);
    const auto* aware = dynamic_cast<const client::EscapeAware*>(form.get());
    REQUIRE(aware != nullptr);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);  // net.timeout_ms
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character('x'));
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    REQUIRE(sets.size() == 1);
    CHECK_FALSE(aware->WantsEscape());

    state.status = "net.timeout_ms: not an integer";
    state.status_is_error = true;
    state.error_path = "net.timeout_ms";
    ++state.generation;
    (void)minimal::testing::RenderFrame(form, 100, 24);
    CHECK(aware->WantsEscape());
    minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    REQUIRE(sets.size() == 2);
    CHECK(sets[1] == std::pair<std::string, std::string>{"net.timeout_ms", "1000"});

    // Accepted: the editor stays closed.
    state.status = "net.timeout_ms saved";
    state.status_is_error = false;
    state.error_path.clear();
    ++state.generation;
    (void)minimal::testing::RenderFrame(form, 100, 24);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("a refused edit whose answer keeps the generation still reopens the editor",
          "[schema_form][regression]") {
    // The bug: the rows were current, so Sync returned before the answer was
    // read -- the text was lost, and a later unrelated rebuild reopened it.
    std::vector<std::pair<std::string, std::string>> sets;
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) {
             sets.emplace_back(p, t);
             state.busy = true;
         }},
        theme);
    const auto* aware = dynamic_cast<const client::EscapeAware*>(form.get());
    REQUIRE(aware != nullptr);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);  // net.timeout_ms
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character('x'));
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    REQUIRE(sets.size() == 1);
    (void)minimal::testing::RenderFrame(form, 100, 24);   // busy
    CHECK_FALSE(aware->WantsEscape());

    state.busy = false;   // refused; the description as it was
    state.status = "net.timeout_ms: not an integer";
    state.status_is_error = true;
    state.error_path = "net.timeout_ms";
    (void)minimal::testing::RenderFrame(form, 100, 24);
    REQUIRE(aware->WantsEscape());
    CHECK(minimal::testing::RenderFrame(form, 100, 24).find("1000x") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);

    // Handled: a later rebuild leaves the editor closed.
    ++state.generation;
    (void)minimal::testing::RenderFrame(form, 100, 24);
    CHECK_FALSE(aware->WantsEscape());
}

TEST_CASE("the plugin modal host gives Escape to an editor that wants it, else closes",
          "[schema_form][modal_host]") {
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    std::vector<std::pair<std::string, std::string>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& p, const std::string& t) { sets.emplace_back(p, t); },
         .on_unset = {}},
        theme);
    auto slot = std::make_shared<ftxui::Component>(form);
    bool show = true;
    int closed = 0;
    auto host = client::MakePluginModalHost(slot, show, [&] { ++closed; });

    minimal::testing::SendEvent(host, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(host, ftxui::Event::ArrowDown);  // net.timeout_ms
    minimal::testing::SendEvent(host, ftxui::Event::Return);     // editing
    minimal::testing::SendEvent(host, ftxui::Event::Escape);     // cancels the edit
    CHECK(closed == 0);
    minimal::testing::SendEvent(host, ftxui::Event::Escape);     // now closes
    CHECK(closed == 1);
    CHECK(sets.empty());
}

namespace {

// The `plugins` endpoint in miniature: answers list/describe/set, records
// what was asked.
class EndpointApi final : public client::plugins::ClientApi {
public:
    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t>,
                                           int) override {
        return std::nullopt;
    }
    std::optional<std::string> PluginCall(const std::string& plugin, const std::string& method,
                                          const std::string& payload) override {
        if (method == "set") {
            ++set_entered_;
            while (hold_) std::this_thread::sleep_for(1ms);  // an answer still on its way
        }
        if (method == "describe") {
            while (hold_describe_) std::this_thread::sleep_for(1ms);
            if (throw_describe_) throw std::runtime_error("the channel broke");
        }
        std::lock_guard<std::mutex> lock(mtx_);
        calls_.push_back(plugin + " " + method + " " + payload);
        cv_.notify_all();
        if (down_) return std::nullopt;  // the server restarting: no answer
        if (method == "list") {
            json rows = json::array({{{"name", "sample"}, {"configurable", true}, {"enabled", true}},
                                     {{"name", "plain"}, {"configurable", false}}});
            // Every other list grows: a rebuilt menu with more rows than the
            // last frame drew.
            if (++lists_ % 2 == 0) {
                for (const char* name : {"extra-a", "extra-b", "extra-c"}) {
                    rows.push_back({{"name", name}, {"configurable", true}, {"enabled", true}});
                }
            }
            for (const auto& row : extra_rows_) rows.push_back(row);
            return rows.dump();
        }
        if (method == "describe") return describe_.dump();
        if (method == "check") return json::object().dump();
        if (method == "set" && wrong_shape_) return "[]";
        if (method == "enable") {
            const json request = json::parse(payload);
            if (request.value("name", "") == "provider-only") {
                return json{{"error", "disabling provider-only would leave no provider"}}.dump();
            }
            return json{{"applied", "restart"}, {"enabled", request.value("enabled", true)}}.dump();
        }
        if (method == "set" && refuse_) return json{{"error", "limit: must be at least 1"}}.dump();
        if (method == "set") return json{{"applied", "live"}, {"changed", {"net.timeout_ms"}}}.dump();
        return std::nullopt;
    }
    std::optional<minimal::v1::ListModelsResponse> ListModels(bool, std::string*) override {
        minimal::v1::ListModelsResponse response;
        for (const char* ref : {"main/alpha", "main/beta"}) response.add_models()->set_ref(ref);
        return response;
    }
    std::optional<minimal::v1::ListAgentPresetsResponse> ListAgentPresets(std::string*) override {
        return std::nullopt;
    }
    std::optional<minimal::v1::ListSessionsResponse> ListSessions(const SessionQuery&,
                                                                  std::string*) override {
        return std::nullopt;
    }
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    client::SubscribeOutcome PluginSubscribe(const std::string&, const std::string&,
                                             const std::string&,
                                             const std::function<bool(const std::string&)>&) override {
        return client::SubscribeOutcome::kError;
    }

    // Waits until `count` calls have arrived; their log.
    std::vector<std::string> WaitFor(std::size_t count) {
        std::unique_lock<std::mutex> lock(mtx_);
        cv_.wait_for(lock, 5s, [&] { return calls_.size() >= count; });
        return calls_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::string> calls_;
    int lists_ = 0;

public:
    std::atomic<bool> down_{false};
    std::atomic<bool> hold_{false};    // `set` waits until cleared
    std::atomic<bool> hold_describe_{false};   // `describe` waits until cleared
    std::atomic<int> set_entered_{0};  // `set` calls begun (before any hold)
    std::atomic<bool> wrong_shape_{false};   // `set` answers a JSON array
    std::atomic<bool> throw_describe_{false};   // `describe` throws
    json describe_ = kDescribe;        // what `describe` answers; set before use
    std::atomic<bool> refuse_{false};  // `set` answers an error
    json extra_rows_ = json::array();  // listed after the usual rows; set before use
};

template <typename Pred>
bool Eventually(Pred pred) {
    for (int i = 0; i < 500; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

}  // namespace

TEST_CASE("config-view's feed: lists every plugin, opens one, sets through the endpoint",
          "[schema_form][config_view]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);

    feed.RefreshList();
    REQUIRE(Eventually([&] { return feed.list().status.empty() && !feed.list().rows.empty(); }));
    CHECK(feed.list().rows.size() == 2);  // "plain" takes no configuration, but can be toggled

    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
    CHECK(feed.form().title == "plugins.d/sample.json");

    feed.Set("net.timeout_ms", "2000");
    REQUIRE(Eventually([&] { return !feed.form().status.empty(); }));
    CHECK(feed.form().status == "net.timeout_ms saved -- applied, no restart needed");
    // list, describe (open), set, describe (the new values).
    const auto calls = api.WaitFor(4);
    REQUIRE(calls.size() == 4);
    CHECK(calls[2] == R"(plugins set {"key":"net.timeout_ms","name":"sample","text":"2000"})");

    feed.Back();
    CHECK(feed.open_plugin().empty());
}

TEST_CASE("config-view's feed: a toggle goes through `enable`, its outcome or refusal kept",
          "[schema_form][config_view][toggle]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Toggle("plain", false);
    REQUIRE(Eventually([&] { return !feed.list().outcome.empty(); }));
    CHECK(feed.list().outcome == "plain off at the next server start");
    feed.Toggle("provider-only", false);
    REQUIRE(Eventually([&] { return feed.list().outcome.find("no provider") != std::string::npos; }));
    const auto calls = api.WaitFor(4);
    CHECK(calls[0] == R"(plugins enable {"enabled":false,"name":"plain"})");
    CHECK(calls[1].rfind("plugins list", 0) == 0);   // the list refreshed after it
}

TEST_CASE("config-view's feed: busy until an edit's answer lands; a refusal names its field",
          "[schema_form][config_view]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));

    api.hold_ = true;
    feed.Set("net.timeout_ms", "2000");
    CHECK(feed.form().busy);
    api.hold_ = false;
    REQUIRE(Eventually([&] { return !feed.form().busy; }));
    CHECK(feed.form().error_path.empty());
    CHECK_FALSE(feed.form().status_is_error);

    api.refuse_ = true;
    feed.Set("net.timeout_ms", "0");
    REQUIRE(Eventually([&] { return feed.form().status_is_error; }));
    CHECK(feed.form().error_path == "net.timeout_ms");
    CHECK(feed.form().status == "limit: must be at least 1");
    CHECK_FALSE(feed.form().busy);
}

TEST_CASE("config-view drops what it showed when a refetch fails", "[schema_form][config_view]") {
    // Regression: across a server restart the first fetch can fail, and the
    // feed kept the old server's rows ("6 set · restart pending") beside the
    // error -- changes the new server had already applied read as pending.
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.RefreshList();
    REQUIRE(Eventually([&] { return !feed.list().rows.empty(); }));
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));

    api.down_ = true;
    feed.Open("sample");
    REQUIRE(Eventually([&] { return feed.form().status_is_error; }));
    CHECK(feed.form().describe.is_null());
    feed.Back();
    REQUIRE(Eventually([&] { return !feed.list().status.empty() && feed.list().status != "loading"; }));
    CHECK(feed.list().rows.empty());
}

TEST_CASE("config-view: an enum and a model ref are chosen from a list, not typed or stepped",
          "[schema_form][config_view]") {
    EndpointApi api;
    api.describe_["schema"]["fields"].push_back(
        {{"path", "model"}, {"type", "string"}, {"default", ""}, {"apply", "live"},
         {"format", "model_ref"}, {"empty_label", "the session's own model"}});
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    const auto* aware = dynamic_cast<const client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    view.feed().Open("sample");
    REQUIRE(Eventually([&] { return !view.feed().form().describe.is_null(); }));
    const auto frame = [&] { return minimal::testing::RenderFrame(component, 100, 30); };
    (void)frame();

    // mode (an enum): its choices, the current one under the cursor.
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    std::string shown = frame();
    CHECK(shown.find("slow  (current)") != std::string::npos);
    CHECK(shown.find("fast  (default)") != std::string::npos);
    CHECK(aware->WantsEscape());  // Escape goes back to the form, not out
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // off
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    auto calls = api.WaitFor(3);  // describe, set, describe
    REQUIRE(calls.size() >= 2);
    CHECK(calls[1] == R"(plugins set {"key":"mode","name":"sample","text":"off"})");
    REQUIRE(Eventually([&] { return !view.feed().form().busy; }));
    CHECK(frame().find("timeout_ms") != std::string::npos);  // back on the form
    CHECK(aware->WantsEscape());   // on the form, Escape steps back to the list

    // model (a model ref; top-level, so right after mode): the server's
    // models, and "empty" to unset.
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    REQUIRE(Eventually([&] { return frame().find("alpha") != std::string::npos; }));
    CHECK(frame().find("empty -- the session's own model") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);  // onto the "main" header...
    (void)frame();                                                 // ...a frame walks past it
    minimal::testing::SendEvent(component, ftxui::Event::Return);      // main/alpha
    calls = api.WaitFor(5);
    REQUIRE(calls.size() >= 4);
    CHECK(calls[3] == R"(plugins set {"key":"model","name":"sample","text":"main/alpha"})");
    REQUIRE(Eventually([&] { return !view.feed().form().busy; }));

    minimal::testing::SendEvent(component, ftxui::Event::Return);  // the chooser again
    REQUIRE(Eventually([&] { return frame().find("alpha") != std::string::npos; }));
    minimal::testing::SendEvent(component, ftxui::Event::Return);  // the "empty" row: unset
    calls = api.WaitFor(7);
    REQUIRE(calls.size() >= 6);
    CHECK(calls[5] == R"(plugins unset {"key":"model","name":"sample"})");

    // Escape in a chooser returns to the form.
    REQUIRE(Eventually([&] { return !view.feed().form().busy; }));
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(aware->WantsEscape());
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    CHECK(frame().find("timeout_ms") != std::string::npos);   // the chooser closed
    minimal::testing::SendEvent(component, ftxui::Event::Escape);   // the form steps back
    CHECK(view.feed().open_plugin().empty());
    CHECK_FALSE(aware->WantsEscape());   // the list: Escape closes the view
}

// A user reported a segfault while moving around /config. This drives the
// whole view -- list and form, through the feed's worker -- with random keys
// and mouse events, rendering only some of the time (a terminal batches
// input: several events can land between two frames). Run it under ASan.
TEST_CASE("config-view survives random navigation, keys and mouse", "[schema_form][config_view]") {
    EndpointApi api;
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();

    std::mt19937 rng(1234);
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    const auto mouse = [&] {
        ftxui::Mouse m;
        const ftxui::Mouse::Button buttons[] = {ftxui::Mouse::Left, ftxui::Mouse::None,
                                                ftxui::Mouse::WheelUp, ftxui::Mouse::WheelDown};
        const ftxui::Mouse::Motion motions[] = {ftxui::Mouse::Pressed, ftxui::Mouse::Released,
                                                ftxui::Mouse::Moved};
        m.button = buttons[pick(4)];
        m.motion = motions[pick(3)];
        m.x = pick(100);
        m.y = pick(30);
        return ftxui::Event::Mouse("", m);
    };
    const ftxui::Event keys[] = {
        ftxui::Event::ArrowUp,   ftxui::Event::ArrowDown, ftxui::Event::ArrowDown,
        ftxui::Event::Return,    ftxui::Event::Return,    ftxui::Event::ArrowLeft,
        ftxui::Event::Backspace, ftxui::Event::Escape,    ftxui::Event::Character('d'),
        ftxui::Event::Character('s'), ftxui::Event::Character('7'), ftxui::Event::PageDown,
        ftxui::Event::Home,      ftxui::Event::End,       ftxui::Event::Tab,
    };
    for (int i = 0; i < 3000; ++i) {
        const ftxui::Event event = pick(3) == 0 ? mouse() : keys[pick(15)];
        minimal::testing::SendEvent(component, event);
        if (pick(3) == 0) (void)minimal::testing::RenderFrame(component, 100, 30);
        if (pick(50) == 0) std::this_thread::sleep_for(2ms);  // let answers land
    }
    SUCCEED("no crash");
}

// --- config-view polish (F1-F7) ------------------------------------------------

TEST_CASE("the form: Backspace stays, Escape and left step back", "[schema_form][polish]") {
    // F1/F2: Backspace is a habitual delete, often pressed right after the
    // editor closed; it used to leave the form. Escape steps back one level.
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    int backs = 0;
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; },
                                               {.on_back = [&] { ++backs; }}, theme);
    const auto* aware = dynamic_cast<const client::EscapeAware*>(form.get());
    REQUIRE(aware != nullptr);
    (void)minimal::testing::RenderFrame(form, 100, 24);
    minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    CHECK(backs == 0);
    CHECK(aware->WantsEscape());   // there is a level to step back to
    minimal::testing::SendEvent(form, ftxui::Event::Escape);
    CHECK(backs == 1);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowLeft);
    CHECK(backs == 2);
    // Without a level to go back to, Escape is the host's (closes the view).
    auto bare = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    CHECK_FALSE(dynamic_cast<const client::EscapeAware*>(bare.get())->WantsEscape());
}

TEST_CASE("the form: only live fields are tagged; the hints follow the row",
          "[schema_form][polish]") {
    // F3, F7.
    client::SchemaFormState state = FormState("t", kDescribe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, {.on_set = [](const std::string&, const std::string&) {},
                                .on_back = [] {}},
        theme);
    std::string frame = minimal::testing::RenderFrame(form, 110, 24);
    CHECK(frame.find("live") != std::string::npos);
    CHECK(frame.find("  restart\n") == std::string::npos);
    CHECK(frame.find("restart ") == frame.find("restart pending"));   // only the pending mark
    CHECK(frame.find("enter/space: toggle") != std::string::npos);   // enabled: a boolean
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);          // mode: set, an enum
    frame = minimal::testing::RenderFrame(form, 110, 24);
    CHECK(frame.find("enter/space: next value") != std::string::npos);
    CHECK(frame.find("d/del: reset to default") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);          // net.timeout_ms
    frame = minimal::testing::RenderFrame(form, 110, 24);
    CHECK(frame.find("enter: edit") != std::string::npos);
    CHECK(frame.find("d/del") == std::string::npos);                 // at its default
}

TEST_CASE("the form: a cut value is shown whole below; widths count columns",
          "[schema_form][polish]") {
    // F4: a cut value shows in full below; widths are display columns.
    json describe = kDescribe;
    describe["schema"]["fields"].push_back({{"path", "net.endpoint_url_that_is_long"},
                                            {"type", "string"},
                                            {"default", ""},
                                            {"apply", "live"}});
    const std::string url = "https://example.invalid/a/very/long/path/that/does/not/fit";
    describe["config"]["net"]["endpoint_url_that_is_long"] = url;
    describe["schema"]["fields"].push_back(
        {{"path", "net.名前名前名前名前名前名前名前名前"}, {"type", "string"}, {"default", "x"},
         {"apply", "live"}});
    client::SchemaFormState state = FormState("t", describe);
    const auto theme = TestTheme();
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    for (int i = 0; i < 4; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    const std::string frame = minimal::testing::RenderFrame(form, 120, 30);
    CHECK(frame.find("= " + url) != std::string::npos);
    // The wide label is cut to the column (minus its indent), not past it:
    // its value starts at the same screen column as every other row's.
    const auto column_after = [&](const std::string& row_needle, const std::string& value) {
        const auto at = frame.find(row_needle);
        const auto line_start = frame.rfind('\n', at) + 1;
        const auto value_at = frame.find(value, at + row_needle.size());
        return client::Utf8ColumnWidth(frame.substr(line_start, value_at - line_start));
    };
    INFO(frame);
    CHECK(column_after("timeout_ms", "1000") == column_after("名前", "x"));
}

TEST_CASE("config-view: filters ignore case; reopening keeps the form and the selection",
          "[schema_form][config_view][polish]") {
    // F5, F6.
    EndpointApi api;
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.feed().RefreshList();
    REQUIRE(Eventually([&] { return !view.feed().list().rows.empty(); }));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    for (const char c : std::string("SAMP")) {
        minimal::testing::SendEvent(component, ftxui::Event::Character(std::string(1, c)));
    }
    CHECK(minimal::testing::RenderFrame(component, 100, 30).find("sample") != std::string::npos);

    view.feed().Open("sample");
    REQUIRE(Eventually([&] { return !view.feed().form().describe.is_null(); }));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);   // mode
    // Read BEFORE OnShow: the reopen it starts is asynchronous, and one that
    // lands before a later read leaves nothing for the wait below to see.
    const auto generation = view.feed().form().generation;
    view.OnShow();                                                 // the view shown again
    CHECK_FALSE(view.feed().form().describe.is_null());            // no "loading" flash
    REQUIRE(Eventually([&] { return view.feed().form().generation > generation; }));
    const std::string frame = minimal::testing::RenderFrame(component, 100, 30);
    CHECK(frame.find("enter: choose") != std::string::npos);   // still on mode (an enum)
}

namespace {

// A plugin whose config holds a list of objects (cost-tracker's rate_sources).
const json kListDescribe = json::parse(R"({
  "name": "lists", "file": "plugins.d/lists.json",
  "schema": {"file": "plugins.d/lists.json", "fields": [
    {"path": "sources", "type": "object_list", "apply": "restart",
     "default": [{"format": "openrouter", "url": "https://or"}],
     "item_template": {"format": "litellm-proxy", "url": "https://"},
     "items": [
       {"path": "format", "type": "enum", "choices": ["litellm", "openrouter", "litellm-proxy"]},
       {"path": "url", "type": "string", "required": true},
       {"path": "api_key", "type": "string", "default": "", "secret": true}
     ]},
    {"path": "timeout_ms", "type": "integer", "default": 10}
  ]},
  "config": {"sources": [{"format": "litellm", "url": "https://a", "api_key": "sk-live"},
                        {"format": "openrouter", "url": "https://b"}]}
})");

void Type(ftxui::Component& form, const std::string& text) {
    for (const char c : text) minimal::testing::SendEvent(form, ftxui::Event::Character(c));
}

}  // namespace

namespace {

// One client plugin to list, and a host that answers a toggle before
// returning -- the SDK lets `done` run whenever the host decides.
class ClientPluginHost final : public client::plugins::HostUi,
                               public client::plugins::HostActions {
public:
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<client::plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    std::vector<client::plugins::ClientPluginInfo> ClientPlugins() const override {
        return {{.id = "tuiplug.so", .name = "tuiplug"}};
    }
    void InsertPrompt(const std::string&) override {}
    void SetTheme(const std::string&) override {}
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override {}
    void OpenSession(const std::string&, bool) override {}
    void SelectMember(const std::string&) override {}
    void SetClientPluginEnabled(const std::string&, bool,
                                std::function<void(const std::string&)> done) override {
        if (done) done("client-plugins.json is not writable");
    }
};

}  // namespace

TEST_CASE("config-view: another plugin opened over an open level gets a fresh form",
          "[schema_form][config_view][regression]") {
    // The bug: the one form kept the first plugin's level (and its draft's
    // path) under the second plugin's title.
    EndpointApi api;
    api.describe_ = kListDescribe;
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.feed().Open("lists");
    REQUIRE(Eventually([&] { return !view.feed().form().describe.is_null(); }));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(component, ftxui::Event::Return);      // its level
    REQUIRE(minimal::testing::RenderFrame(component, 100, 30).find("sources › #1") != std::string::npos);
    view.feed().Open("other");   // as `/config other` does
    REQUIRE(Eventually([&] { return !view.feed().form().describe.is_null(); }));
    CHECK(minimal::testing::RenderFrame(component, 100, 30).find("sources › #1") == std::string::npos);

    // Back on the list and the same plugin again: no level left over either.
    minimal::testing::SendEvent(component, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    REQUIRE(minimal::testing::RenderFrame(component, 100, 30).find("sources › #1") != std::string::npos);
    view.feed().Back();   // as a bare `/config` does
    (void)minimal::testing::RenderFrame(component, 100, 30);
    view.feed().Open("other");
    REQUIRE(Eventually([&] { return !view.feed().form().describe.is_null(); }));
    CHECK(minimal::testing::RenderFrame(component, 100, 30).find("sources › #1") == std::string::npos);
}

TEST_CASE("config-view: a client plugin toggle refused at once stays off",
          "[schema_form][config_view][toggle]") {
    EndpointApi api;
    ClientPluginHost host;
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), &host, &host);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.feed().RefreshList();
    REQUIRE(Eventually([&] { return !view.feed().list().rows.empty(); }));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    Type(component, "tuiplug");
    (void)minimal::testing::RenderFrame(component, 100, 30);
    minimal::testing::SendEvent(component, ftxui::Event::Character(' '));
    const std::string frame = minimal::testing::RenderFrame(component, 100, 30);
    INFO(frame);
    CHECK(frame.find("not writable") != std::string::npos);
    CHECK(frame.find("at TUI restart") == std::string::npos);
}

TEST_CASE("form rows: an object list shows a row per item, masked, and an add row",
          "[schema_form][object_list]") {
    const auto rows = client::BuildFormRows(kListDescribe);
    REQUIRE(rows.size() == 5);
    CHECK(rows[0].path == "sources");
    CHECK(rows[0].shown == "2 entries");
    CHECK(rows[1].item == 0);
    CHECK(rows[1].shown == "litellm  https://a  \"****\"");   // a literal key never shows
    CHECK(rows[2].item == 1);
    CHECK(rows[2].shown == "openrouter  https://b");
    CHECK(rows[3].add_item);
    CHECK(rows[4].path == "timeout_ms");
    CHECK(client::ActionFor(rows[1]) == client::FormAction::kOpen);
    CHECK(client::ActionFor(rows[3]) == client::FormAction::kOpen);

    CHECK(client::ItemDraft(rows[3]) == json({{"format", "litellm-proxy"}, {"url", "https://"}}));
    CHECK(client::ListMoved(client::ListOf(rows[1]), 1, -1)[0]["url"] == "https://b");
    CHECK(client::ListWithout(client::ListOf(rows[1]), 0).size() == 1);

    json item = client::ItemDraft(rows[1]);
    const auto item_rows = client::BuildFormRows(client::ItemDescribe(rows[0], item));
    REQUIRE(item_rows.size() == 3);
    std::string error;
    CHECK_FALSE(client::SetItemField(item, item_rows[0], "nonsense", error));
    CHECK(error.find("must be one of") != std::string::npos);
    CHECK(client::SetItemField(item, item_rows[1], "https://c", error));
    CHECK(item["url"] == "https://c");
}

TEST_CASE("schema form: Enter on a list holding a secret never puts the key in the editor",
          "[schema_form][object_list][security]") {
    // The list's own row (not an item, not the add row) fell through to
    // kEdit, and EditText dumped its literal value -- every item's api_key
    // on screen. The rows mask it; the editor must not undo that.
    const auto rows = client::BuildFormRows(kListDescribe);
    REQUIRE(rows.size() == 5);
    REQUIRE(rows[0].holds_secret);
    CHECK(client::EditText(rows[0]).find("sk-live") == std::string::npos);

    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<std::pair<std::string, std::string>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, text);
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::Return);   // the list's own row
    const std::string frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sk-live") == std::string::npos);
    CHECK(frame.find("holds a secret") != std::string::npos);
    // Nothing was opened, so nothing typed can replace the list.
    Type(form, "x");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    CHECK(sets.empty());
}

TEST_CASE("schema form: an item opens as its own form and saves the whole list on leaving",
          "[schema_form][object_list]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<std::pair<std::string, std::string>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, text);
             state.busy = true;
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // open it
    std::string frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sources › #1") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // url
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // edit
    for (int i = 0; i < 9; ++i) minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    Type(form, "https://z");
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // into the draft only
    CHECK(sets.empty());
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // save and back
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].first == "sources");
    const json sent = json::parse(sets[0].second);
    REQUIRE(sent.size() == 2);
    CHECK(sent[0]["url"] == "https://z");
    CHECK(sent[0]["api_key"] == "sk-live");   // untouched fields go back as they were
    CHECK(sent[1] == kListDescribe["config"]["sources"][1]);

    // Refused: the item stays open with the plugin's reason.
    state.busy = false;
    state.generation = 2;
    state.status = "sources[0].url: unreachable";
    state.status_is_error = true;
    frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sources › #1") != std::string::npos);
    CHECK(frame.find("unreachable") != std::string::npos);

    // Accepted: back on the list, the item selected.
    minimal::testing::SendEvent(form, ftxui::Event::Escape);
    REQUIRE(sets.size() == 2);
    state.busy = false;
    state.generation = 3;
    state.status = "saved";
    state.status_is_error = false;
    frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sources › #1") == std::string::npos);   // the item form's title
    CHECK(frame.find("2 entries") != std::string::npos);
}

TEST_CASE("schema form: items are added, deleted on a second d, and moved",
          "[schema_form][object_list]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<json> sent;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string&, const std::string& text) {
             sent.push_back(json::parse(text));
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // #1
    minimal::testing::SendEvent(form, ftxui::Event::Character('J'));
    REQUIRE(sent.size() == 1);
    CHECK(sent[0][0]["url"] == "https://b");
    CHECK(sent[0][1]["url"] == "https://a");

    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(sent.size() == 1);   // armed, not done
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("d again to delete") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    REQUIRE(sent.size() == 2);
    CHECK(sent[1].size() == 1);

    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // + add
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("(new)") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // a new item saves as is
    REQUIRE(sent.size() == 3);
    CHECK(sent[2].size() == 3);
    CHECK(sent[2][2] == json({{"format", "litellm-proxy"}, {"url", "https://"}}));
}

namespace {

// A plugin with a map of priced models (cost-tracker's rates) and a rubric
// with no schema (decision-advisor's questions).
const json kStructuredDescribe = json::parse(R"({
  "name": "structured", "file": "plugins.d/structured.json",
  "schema": {"file": "plugins.d/structured.json", "fields": [
    {"path": "rates", "type": "object_map", "apply": "live", "default": {},
     "key": {"doc": "the model id", "format": "model_id"},
     "item_template": {"input": 0, "output": 0},
     "items": [{"path": "input", "type": "number"}, {"path": "output", "type": "number"},
               {"path": "tier", "type": "enum", "choices": ["low", "high"]}]},
    {"path": "questions", "type": "json"}
  ]},
  "config": {
    "rates": {"gpt-4.1": {"input": 2, "output": 8}},
    "questions": {"action": {"type": "choice", "criteria": {"allow": "safe", "deny": "harm"}},
                  "tags": ["a", "b"]}
  }
})");

struct Picks {
    std::vector<client::PickRequest> requests;
};

}  // namespace

TEST_CASE("form rows: a map shows an entry per name; its form names it, renamed or not twice",
          "[schema_form][object_map]") {
    const auto rows = client::BuildFormRows(kStructuredDescribe);
    REQUIRE(rows.size() >= 4);
    CHECK(rows[0].shown == "1 entry");
    CHECK(rows[1].item_key == "gpt-4.1");   // a dotted name is a name, not a group
    CHECK(rows[1].label == "gpt-4.1");
    CHECK(rows[1].shown == "2  8");
    CHECK(rows[2].add_item);
    CHECK(client::ActionFor(rows[1]) == client::FormAction::kOpen);
    CHECK(client::ActionFor(rows[3], true) == client::FormAction::kOpen);   // questions: inferred

    json draft = client::ItemDraft(rows[1]);
    CHECK(draft[client::kMapKeyField] == "gpt-4.1");
    const auto entry_rows = client::BuildFormRows(client::ItemDescribe(rows[0], draft));
    REQUIRE(entry_rows.size() == 4);
    CHECK(entry_rows[0].label == "name");
    CHECK(client::ActionFor(entry_rows[0], /*can_pick=*/true) == client::FormAction::kPick);

    json map = rows[0].value;
    std::string error;
    draft[client::kMapKeyField] = "gpt-5";
    CHECK(client::MapWithEntry(map, "gpt-4.1", draft, error));
    CHECK(map.contains("gpt-5"));
    CHECK_FALSE(map.contains("gpt-4.1"));
    CHECK(map["gpt-5"] == json({{"input", 2}, {"output", 8}}));
    json taken = client::ItemDraft(rows[2]);   // a new entry
    taken[client::kMapKeyField] = "gpt-5";
    CHECK_FALSE(client::MapWithEntry(map, "", taken, error));
    CHECK(error.find("already") != std::string::npos);
    taken[client::kMapKeyField] = "";
    CHECK_FALSE(client::MapWithEntry(map, "", taken, error));
}

TEST_CASE("schema form: a map entry's name is chosen into the draft; the map goes out once",
          "[schema_form][object_map]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/structured.json", kStructuredDescribe);
    std::vector<std::pair<std::string, json>> sets;
    Picks picks;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, json::parse(text));
             state.busy = true;
         },
         .on_pick = [&](const client::PickRequest& request) { picks.requests.push_back(request); }},
        theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // gpt-4.1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // its form
    CHECK(minimal::testing::RenderFrame(form, 110, 30).find("rates › gpt-4.1") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // name: the chooser
    REQUIRE(picks.requests.size() == 1);
    CHECK(picks.requests[0].field.value("format", "") == "model_id");
    CHECK(picks.requests[0].current == "gpt-4.1");
    picks.requests[0].deliver("gpt-4.1-mini");                // chosen: into the draft
    CHECK(sets.empty());
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // tier
    minimal::testing::SendEvent(form, ftxui::Event::Character(' '));   // space: next value
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // keep it: the map goes out
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].first == "rates");
    CHECK(sets[0].second == json({{"gpt-4.1-mini", {{"input", 2}, {"output", 8}, {"tier", "low"}}}}));
}

TEST_CASE("schema form: a schema-less value opens as forms, level by level, and goes out once",
          "[schema_form][inferred]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/structured.json", kStructuredDescribe);
    std::vector<std::pair<std::string, json>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, json::parse(text));
             state.busy = true;
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // questions
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // { action, tags }
    std::string frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("{…} 2 keys") != std::string::npos);   // action: a nested object
    CHECK(frame.find("[…] 2 items") != std::string::npos);  // tags
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // action: { criteria, type }
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // criteria: { allow, deny }
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // allow: edit
    for (int i = 0; i < 4; ++i) minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    Type(form, "harmless");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character('a'));   // a new member
    Type(form, "review");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    Type(form, "unsure");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowUp);      // from review (added last) to deny
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));   // deleted
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::Escape);   // up, up, out
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].first == "questions");
    const json expect = {
        {"action", {{"type", "choice"}, {"criteria", {{"allow", "harmless"}, {"review", "unsure"}}}}},
        {"tags", {"a", "b"}}};
    CHECK(sets[0].second == expect);

    // `e`: the raw line, the escape hatch.
    state.busy = false;
    state.generation = 2;
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::Character('e'));
    CHECK(minimal::testing::RenderFrame(form, 110, 30).find("enter: save") != std::string::npos);
}

TEST_CASE("schema form: leaving a nested level lands on the row it was opened from",
          "[schema_form][inferred][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/structured.json", kStructuredDescribe);
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // questions
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // { action, tags }
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // tags
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    REQUIRE(minimal::testing::RenderFrame(form, 110, 30).find("› tags") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // back, untouched
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // tags again, not action
    CHECK(minimal::testing::RenderFrame(form, 110, 30).find("› tags") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Character('x'));   // discarded: the same
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    CHECK(minimal::testing::RenderFrame(form, 110, 30).find("› tags") != std::string::npos);
}

// "" is a valid JSON member name: leaving its level must write it back as a
// member, not as the whole field's value.
TEST_CASE("schema form: a member named \"\" is written back as a member",
          "[schema_form][inferred]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/blank.json", json::parse(R"({
      "name": "blank", "file": "plugins.d/blank.json",
      "schema": {"file": "plugins.d/blank.json", "fields": [{"path": "q", "type": "json"}]},
      "config": {"q": {"": {"a": 1}}}
    })"));
    std::vector<std::pair<std::string, json>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, json::parse(text));
             state.busy = true;
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::Return);   // q: { "" }
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::Return);   // "": { a }
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::Return);   // a: edit
    minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    Type(form, "2");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    for (int i = 0; i < 2; ++i) minimal::testing::SendEvent(form, ftxui::Event::Escape);   // up, out
    REQUIRE(sets.size() == 1);
    CHECK(sets[0].first == "q");
    CHECK(sets[0].second == json{{"", {{"a", 2}}}});
}

TEST_CASE("form rows carry the plugin's check findings; an entry the worst of its fields'",
          "[schema_form][config_check]") {
    json describe = kListDescribe;
    describe["checks"] = {{"state", "done"},
                          {"results",
                           {{{"path", "timeout_ms"}, {"level", "ok"}, {"message", "fine"}},
                            {{"path", "sources[0].url"}, {"level", "ok"}, {"message", "12 models"}},
                            {{"path", "sources[1].url"}, {"level", "error"}, {"message", "HTTP 404"}},
                            {{"path", "sources[1].api_key"}, {"level", "warning"}, {"message", "w"}}}}};
    const auto rows = client::BuildFormRows(describe);
    CHECK(rows[1].check_level == "ok");
    CHECK(rows[2].check_level == "error");
    CHECK(rows[2].check_message == "HTTP 404");
    CHECK(rows[4].check_level == "ok");   // timeout_ms
    // The "+" row carries no mark: the list's is the list row's.
    REQUIRE(rows[3].add_item);
    CHECK(rows[3].check_level.empty());
    CHECK(client::CheckSummary(describe) == "checks: 1 error, 1 warning");
    describe["checks"]["state"] = "running";
    CHECK(client::CheckSummary(describe) == "checking...");
    // A hook that has not run: said, not blank (no hook at all: null, blank).
    describe["checks"]["state"] = "idle";
    CHECK(client::CheckSummary(describe) == "checks: not run yet");
    CHECK(client::CheckSummary(json{{"checks", nullptr}}).empty());
    describe["checks"]["state"] = "done";
    const json under = client::ChecksUnder(describe["checks"], "sources[1].");
    REQUIRE(under.at("results").size() == 2);
    CHECK(under.at("results")[0].at("path") == "url");
}

TEST_CASE("form helpers: wrong-typed schema keys and values in the way answer, never throw",
          "[schema_form]") {
    // Each threw json::type_error (or ConfigSet's invalid_argument) out of
    // a key handler, which ended the TUI.
    client::FormRow row;
    row.type = "enum";
    row.field = {{"path", "level"}, {"choices", {1, 2}}, {"secret", "yes"}};
    row.value = 1;
    CHECK(client::NextValueText(row) == "2");
    row.value = "other";
    CHECK(client::NextValueText(row) == "1");
    row.field["choices"] = "not a list";
    CHECK_NOTHROW(client::NextValueText(row));
    CHECK_NOTHROW(client::EditText(row));
    CHECK(client::SubmitSaves(row, ""));   // "secret": "yes" is no flag

    client::FormRow nested;
    nested.path = "auth.key";
    nested.field = {{"path", "auth.key"}, {"type", "string"}};
    json parent = {{"auth", "a string in the way"}};
    const json before = parent;
    std::string error;
    CHECK_FALSE(client::SetNode(parent, nested, "v", error));
    CHECK_FALSE(error.empty());
    CHECK(parent == before);
    json fine = json::object();
    CHECK(client::SetNode(fine, nested, "v", error));
    CHECK(fine == json{{"auth", {{"key", "v"}}}});
}

TEST_CASE("an entry's own finding shows inside its form, as on its row", "[schema_form][config_check]") {
    // EntryCheck matched a finding at "sources[1]" itself; ChecksUnder dropped
    // it, so the entry's form said nothing of the error its row showed.
    const json checks = {
        {"state", "done"},
        {"results", {{{"path", "sources[1]"}, {"level", "error"}, {"message", "duplicate"}},
                     {{"path", "sources[10].url"}, {"level", "error"}, {"message", "other"}}}}};
    const json under = client::ChecksUnder(checks, "sources[1].");
    REQUIRE(under.at("results").size() == 1);
    CHECK(under.at("results")[0].at("path") == "");
    CHECK(under.at("results")[0].at("message") == "duplicate");
}

TEST_CASE("schema form: findings show on their fields, `c` checks again, an entry shows its own",
          "[schema_form][config_check]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    state.describe["checks"] = {
        {"state", "done"},
        {"results", {{{"path", "sources[1].url"}, {"level", "error"}, {"message", "HTTP 404"}}}}};
    int checks = 0;
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; },
                                               {.on_set = [](const std::string&, const std::string&) {},
                                                .on_check = [&] { ++checks; }},
                                               theme);
    std::string frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("checks: 1 error") != std::string::npos);
    CHECK(frame.find("c: check again") != std::string::npos);
    CHECK(frame.find("✗") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Character('c'));
    CHECK(checks == 1);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // entry 2
    CHECK(minimal::testing::RenderFrame(form, 110, 30).find("HTTP 404") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // its form
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // url
    frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("sources › #2") != std::string::npos);
    CHECK(frame.find("HTTP 404") != std::string::npos);   // the url's own finding, pinned
}

TEST_CASE("schema form: a finding about an entry itself shows inside its form",
          "[schema_form][config_check]") {
    // ChecksUnder kept it (path ""), but only the top level drew such
    // findings: inside the entry's form it went unshown.
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    state.describe["checks"] = {
        {"state", "done"},
        {"results", {{{"path", "sources[1]"}, {"level", "error"}, {"message", "a duplicate entry"}}}}};
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, {.on_set = [](const std::string&, const std::string&) {}}, theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // entry 2
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // its form
    const std::string frame = minimal::testing::RenderFrame(form, 110, 30);
    REQUIRE(frame.find("sources › #2") != std::string::npos);
    CHECK(frame.find("a duplicate entry") != std::string::npos);
}

TEST_CASE("form helpers: a map's key descriptor or entry name of another type answers",
          "[schema_form][object_map]") {
    client::FormRow map;
    map.type = "object_map";
    map.path = "servers";
    map.field = {{"path", "servers"}, {"type", "object_map"}, {"key", "not an object"},
                 {"items", json::array()}};
    CHECK_NOTHROW(client::ItemDescribe(map, json::object()));
    json servers = json::object();
    std::string error;
    json draft = {{std::string(client::kMapKeyField), 7}};
    CHECK_FALSE(client::MapWithEntry(servers, "", draft, error));
    CHECK_FALSE(error.empty());
    CHECK(servers.empty());
    CHECK_FALSE(client::MapWithEntry(servers, "", json::array(), error));
    json in_the_way = "a string";   // refused: not made an object either
    CHECK_FALSE(client::MapWithEntry(in_the_way, "", draft, error));
    CHECK(in_the_way == "a string");

    client::FormRow member;   // index 5 of a two-item array: no such item
    member.path = "5";
    member.field = {{"path", "5"}, {"member", true}};
    json items = json::array({1, 2});
    error.clear();
    CHECK_FALSE(client::SetNode(items, member, 3, error));
    CHECK_FALSE(error.empty());
    CHECK(items == json::array({1, 2}));
    CHECK(client::SchemaFlag(json{{"member", true}}, "member"));
    CHECK_FALSE(client::SchemaFlag(json{{"member", "true"}}, "member"));
    CHECK_FALSE(client::SchemaFlag(json::array(), "member"));
}

TEST_CASE("config-view: a toggle waiting for its restart leads with the state now",
          "[schema_form][config_view]") {
    // "on (at server restart)" read as on, for a plugin running now and
    // going OFF at the restart.
    EndpointApi api;
    api.extra_rows_ = json::array(
        {{{"name", "goingoff"}, {"configurable", true}, {"enabled", true},
          {"enabled_in_file", false}, {"loaded", true}}});
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.feed().RefreshList();
    REQUIRE(Eventually([&] { return !view.feed().list().rows.empty(); }));
    const std::string frame = minimal::testing::RenderFrame(component, 120, 30);
    INFO(frame);
    CHECK(frame.find("on  \u2192 off at server restart") != std::string::npos);
}

TEST_CASE("config-view: Escape on the list clears a typed filter before the host closes it",
          "[schema_form][config_view]") {
    EndpointApi api;
    config_view::ConfigView view(&api, &minimal_test::CoreWidgetKit(), nullptr);
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.feed().RefreshList();
    REQUIRE(Eventually([&] { return !view.feed().list().rows.empty(); }));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    auto* aware = dynamic_cast<client::EscapeAware*>(component.get());
    REQUIRE(aware != nullptr);
    CHECK_FALSE(aware->WantsEscape());
    minimal::testing::SendEvent(component, ftxui::Event::Character("sam"));
    (void)minimal::testing::RenderFrame(component, 100, 30);
    CHECK(aware->WantsEscape());
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    (void)minimal::testing::RenderFrame(component, 100, 30);
    CHECK_FALSE(aware->WantsEscape());
}

// --- review fixes ---------------------------------------------------------------

namespace {

// Callbacks with only on_set (aggregate init would leave the rest implicit).
client::SchemaFormCallbacks SetsTo(std::function<void(const std::string&, const std::string&)> on_set) {
    client::SchemaFormCallbacks callbacks;
    callbacks.on_set = std::move(on_set);
    return callbacks;
}

}  // namespace

TEST_CASE("schema form: a refusal that leaves the description as it was still answers the commit",
          "[schema_form][object_list][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<std::string> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        SetsTo([&](const std::string&, const std::string& text) {
             sets.push_back(text);
             state.busy = true;
         }),
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // open it
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // url
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    Type(form, "x");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // out: the list goes
    REQUIRE(sets.size() == 1);
    (void)minimal::testing::RenderFrame(form, 100, 30);           // saving...
    // Refused, the generation unchanged: nothing about the description moved.
    state.busy = false;
    state.status = "sources[0].url: unreachable";
    state.status_is_error = true;
    const std::string frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sources › #1") != std::string::npos);
    CHECK(frame.find("unreachable") != std::string::npos);
    // Keys work again: leaving sends the draft once more.
    minimal::testing::SendEvent(form, ftxui::Event::Escape);
    CHECK(sets.size() == 2);
}

TEST_CASE("schema form: a level left on a source at generation 0 shows the form again",
          "[schema_form][object_list][regression]") {
    // The bug: leaving reset the built generation to 0, which such a source
    // matched -- the level's rows stayed, read as the form's.
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    state.generation = 0;
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    REQUIRE(minimal::testing::RenderFrame(form, 100, 30).find("2 entries") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // open it
    REQUIRE(minimal::testing::RenderFrame(form, 100, 30).find("sources › #1") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // out, nothing changed
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("2 entries") != std::string::npos);
}

TEST_CASE("schema form: an editor whose field is gone after a refresh sends nothing",
          "[schema_form][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/sample.json", kDescribe);
    std::vector<std::pair<std::string, std::string>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        SetsTo([&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, text);
         }),
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // net.timeout_ms
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // editing it
    // A refresh lands without that field.
    json describe = kDescribe;
    auto& fields = describe["schema"]["fields"];
    fields.erase(std::remove_if(fields.begin(), fields.end(),
                                [](const json& f) { return f.value("path", "") == "net.timeout_ms"; }),
                 fields.end());
    state.describe = describe;
    state.generation = 2;
    const std::string frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("edit was dropped") != std::string::npos);
    Type(form, "5");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    CHECK(std::none_of(sets.begin(), sets.end(),
                       [](const auto& set) { return set.second.find('5') != std::string::npos; }));
}

TEST_CASE("schema form: a set secret in an item takes a second d, as on the form",
          "[schema_form][object_list][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<json> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        SetsTo([&](const std::string&, const std::string& text) {
             sets.push_back(json::parse(text));
             state.busy = true;
         }),
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // open it
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // url
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // api_key
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("d again") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // leaves: nothing changed
    CHECK(sets.empty());

    // Asked twice, it goes: the list goes out with that item's key reset.
    state.busy = false;
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // item #1 again (still selected)
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // api_key
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    minimal::testing::SendEvent(form, ftxui::Event::Character('d'));
    minimal::testing::SendEvent(form, ftxui::Event::Escape);
    REQUIRE(sets.size() == 1);
    REQUIRE(sets[0].is_array());
    CHECK(sets[0][0].value("api_key", "") != "sk-live");
}

TEST_CASE("schema form: leaving an item unedited lands back on that item",
          "[schema_form][object_list][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, SetsTo([](const std::string&, const std::string&) {}), theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #2
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // open it
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // back, no edits
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("sources #2") != std::string::npos);
}

TEST_CASE("schema form: a refused new member's name stays in its editor; an added one is selected",
          "[schema_form][inferred][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/structured.json", kStructuredDescribe);
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, SetsTo([](const std::string&, const std::string&) {}), theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // questions
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // { action, tags }
    minimal::testing::SendEvent(form, ftxui::Event::Character('a'));
    Type(form, "tags");
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // taken
    std::string frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("already there") != std::string::npos);
    CHECK(frame.find("new key: ") != std::string::npos);      // still editing
    for (int i = 0; i < 4; ++i) minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    // A comment key would vanish on the next read: refused the same way.
    Type(form, "//x");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("cannot start with //") != std::string::npos);
    CHECK(frame.find("new key: ") != std::string::npos);
    for (int i = 0; i < 3; ++i) minimal::testing::SendEvent(form, ftxui::Event::Backspace);
    Type(form, "b");   // sorts between action and tags
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    Type(form, "1");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    // The pinned detail is the selected row's: the new member's.
    frame = minimal::testing::RenderFrame(form, 110, 30);
    CHECK(frame.find("b (") != std::string::npos);
}

TEST_CASE("config-view's feed: a description fetched ahead of an edit leaves the form busy",
          "[schema_form][config_view][regression]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
    api.hold_ = true;
    feed.Refresh();                       // a describe queued ahead of the edit
    feed.Set("net.timeout_ms", "2000");
    REQUIRE(Eventually([&] { return api.set_entered_ == 1; }));   // the describe has landed
    CHECK(feed.form().busy);
    api.hold_ = false;
    REQUIRE(Eventually([&] { return !feed.form().busy; }));
    CHECK(feed.form().status == "net.timeout_ms saved -- applied, no restart needed");
}

TEST_CASE("config-view's feed: a check that passes keeps the last edit's outcome",
          "[schema_form][config_view][regression]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
    feed.Set("net.timeout_ms", "2000");
    REQUIRE(Eventually([&] { return !feed.form().busy && !feed.form().status.empty(); }));
    const auto generation = feed.form().generation;
    feed.Check();
    REQUIRE(Eventually([&] { return feed.form().generation > generation; }));
    CHECK(feed.form().status == "net.timeout_ms saved -- applied, no restart needed");
}

TEST_CASE("config-view's feed: an edit answered in the wrong shape is an error, not busy for good",
          "[schema_form][config_view][regression]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
    api.wrong_shape_ = true;
    feed.Set("net.timeout_ms", "2000");
    REQUIRE(Eventually([&] { return !feed.form().busy; }));
    CHECK(feed.form().status_is_error);
    CHECK(feed.form().error_path == "net.timeout_ms");
}

TEST_CASE("config-view's feed: another plugin's form does not inherit a running check",
          "[schema_form][config_view][regression]") {
    EndpointApi api;
    api.describe_["checks"] = {{"state", "running"}};
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return feed.form_check_running(); }));
    api.hold_describe_ = true;
    feed.Open("other");
    CHECK_FALSE(feed.form_check_running());
    api.describe_.erase("checks");
    api.hold_describe_ = false;
}

TEST_CASE("config-view's feed: an edit whose describe call throws does not leave the form busy",
          "[schema_form][config_view][regression]") {
    EndpointApi api;
    config_view::ConfigFeed feed(&api, nullptr);
    feed.Open("sample");
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
    api.throw_describe_ = true;
    feed.Set("net.timeout_ms", "2000");
    REQUIRE(Eventually([&] { return !feed.form().busy; }));
    CHECK(feed.form().status_is_error);
    api.throw_describe_ = false;
    feed.Open("sample");   // and later descriptions still land
    REQUIRE(Eventually([&] { return !feed.form().describe.is_null(); }));
}

TEST_CASE("schema form: an owner that refuses inside on_set does not leave the level waiting",
          "[schema_form][object_list][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    std::vector<std::string> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        SetsTo([&](const std::string&, const std::string& text) {
            sets.push_back(text);
            // Answered at once: no busy, the description as it was.
            state.status = "refused";
            state.status_is_error = true;
        }),
        theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #1
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // url
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    Type(form, "x");
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // out: refused at once
    REQUIRE(sets.size() == 1);
    const std::string frame = minimal::testing::RenderFrame(form, 100, 30);
    CHECK(frame.find("sources › #1") != std::string::npos);   // the level stays, with its draft
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // keys work: it goes again
    CHECK(sets.size() == 2);
}

TEST_CASE("schema form: discarding an item with x lands back on that item",
          "[schema_form][object_list][regression]") {
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; }, SetsTo([](const std::string&, const std::string&) {}), theme);
    (void)minimal::testing::RenderFrame(form, 100, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // item #2
    minimal::testing::SendEvent(form, ftxui::Event::Return);
    minimal::testing::SendEvent(form, ftxui::Event::Character('x'));
    CHECK(minimal::testing::RenderFrame(form, 100, 30).find("sources #2") != std::string::npos);
}

TEST_CASE("schema form: a finding about the plugin as a whole is shown below the summary",
          "[schema_form][config_check]") {
    // Path "": no field row holds it, and the form showed it nowhere -- the
    // summary counted an error the user could not read.
    const auto theme = TestTheme();
    auto state = FormState("plugins.d/lists.json", kListDescribe);
    state.describe["checks"] = {
        {"state", "done"},
        {"results",
         {{{"path", ""}, {"level", "error"}, {"message", "the endpoint refused the key"}},
          {{"path", "timeout_ms"}, {"level", "ok"}, {"message", "fine"}},
          "not a finding"}}};
    const auto plugin = client::PluginChecks(state.describe);
    REQUIRE(plugin.size() == 1);
    CHECK(plugin[0].check_level == "error");
    CHECK(client::CheckSummary(state.describe) == "checks: 1 error");
    auto form = client::ui_kit::MakeSchemaForm([&] { return state; }, {}, theme);
    const std::string frame = minimal::testing::RenderFrame(form, 110, 30);
    INFO(frame);
    CHECK(frame.find("the endpoint refused the key") != std::string::npos);
}

TEST_CASE("form rows: an item's dotted field shows its nested value in the item's line",
          "[schema_form][object_list]") {
    const json describe = json::parse(R"({
      "name": "nested", "file": "plugins.d/nested.json",
      "schema": {"file": "plugins.d/nested.json", "fields": [
        {"path": "sources", "type": "object_list", "apply": "restart",
         "items": [
           {"path": "name", "type": "string"},
           {"path": "auth.kind", "type": "string", "default": "none"}
         ]}
      ]},
      "config": {"sources": [{"name": "a", "auth": {"kind": "bearer"}}]}
    })");
    const auto rows = client::BuildFormRows(describe);
    REQUIRE(rows.size() >= 2);
    REQUIRE(rows[1].item == 0);
    // The default showed: the line read `auth.kind` as one literal key.
    CHECK(rows[1].shown == "a  bearer");
}

TEST_CASE("schema form: a json field edits as JSON text its parser takes back",
          "[schema_form]") {
    client::FormRow row;
    row.field = json::object();
    row.type = "json";
    row.value = "text";
    CHECK(client::EditText(row) == "\"text\"");
    row.value = nullptr;
    CHECK(client::EditText(row) == "null");
    row.type = "string";
    row.value = "text";
    CHECK(client::EditText(row) == "text");
}

TEST_CASE("schema form: a map entry's name cannot start with //", "[schema_form][object_map]") {
    json map = json::object();
    json draft = {{client::kMapKeyField, "//note"}, {"input", 1}};
    std::string error;
    CHECK_FALSE(client::MapWithEntry(map, "", draft, error));
    CHECK(error.find("//") != std::string::npos);
    CHECK(map.empty());
}

TEST_CASE("schema form: a map entry left untouched is not written back, whatever it holds",
          "[schema_form][object_map]") {
    // The stored value is not an object: the entry's form opens on a stand-in
    // ({}), and leaving it untouched wrote that stand-in over the value.
    const auto theme = TestTheme();
    json describe = kStructuredDescribe;
    describe["config"]["rates"] = {{"gpt-4.1", "legacy"}};
    auto state = FormState("plugins.d/structured.json", describe);
    std::vector<std::pair<std::string, json>> sets;
    auto form = client::ui_kit::MakeSchemaForm(
        [&] { return state; },
        {.on_set = [&](const std::string& path, const std::string& text) {
             sets.emplace_back(path, json::parse(text));
             state.busy = true;
         }},
        theme);
    (void)minimal::testing::RenderFrame(form, 110, 30);
    minimal::testing::SendEvent(form, ftxui::Event::ArrowDown);   // gpt-4.1
    minimal::testing::SendEvent(form, ftxui::Event::Return);      // its form
    REQUIRE(minimal::testing::RenderFrame(form, 110, 30).find("rates › gpt-4.1") != std::string::npos);
    minimal::testing::SendEvent(form, ftxui::Event::Escape);      // leave it, untouched
    CHECK(sets.empty());
}
