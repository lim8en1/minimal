// The widget kit's model selector (view/model_selector.hpp): the model
// picker plus its own fetch.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "minimal/client/sdk/task_worker.hpp"
#include "model_selector.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

client::Theme TestTheme() {
    return client::Theme::Parse(R"({"name":"test","colors":{}})", client::ColorDepth::Truecolor);
}

v1::ListModelsResponse Models(std::initializer_list<const char*> refs) {
    v1::ListModelsResponse response;
    for (const char* ref : refs) response.add_models()->set_ref(ref);
    return response;
}

// A model source the test controls: answers when released, records calls.
class Source {
public:
    std::optional<v1::ListModelsResponse> Fetch(bool refresh, std::string& error) {
        std::unique_lock<std::mutex> lock(mtx_);
        refreshes_.push_back(refresh);
        cv_.wait(lock, [this] { return released_; });
        if (fail_) {
            error = "the server is away";
            return std::nullopt;
        }
        return Models({"main/alpha", "main/beta", "other/gamma"});
    }
    void Release(bool fail = false) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            released_ = true;
            fail_ = fail;
        }
        cv_.notify_all();
    }
    std::vector<bool> refreshes() {
        std::lock_guard<std::mutex> lock(mtx_);
        return refreshes_;
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    bool released_ = false;
    bool fail_ = false;
    std::vector<bool> refreshes_;
};

template <typename Pred>
bool Eventually(Pred pred) {
    for (int i = 0; i < 500; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

// The caller's worker every selector fetches on: test-lived, like a view's.
void PostOn(client::ModelSelectorSpec& spec, client::plugins::TaskWorker& worker) {
    spec.post = [&worker](std::function<void()> task) { worker.Post(std::move(task)); };
}

client::ModelSelectorSpec SpecOver(Source& source, client::plugins::TaskWorker& worker) {
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [&source](bool refresh, std::string& error) {
        return source.Fetch(refresh, error);
    };
    spec.leading_row_label = "off (untagged)";
    spec.leading_row_id = "<unset>";
    return spec;
}

}  // namespace

TEST_CASE("the model selector loads the list itself, then picks a model or the leading row",
          "[model_selector]") {
    Source source;
    client::plugins::TaskWorker worker("test");  // after `source`: joined first
    std::vector<std::string> picked;
    const auto theme = TestTheme();
    auto selector = client::ui_kit::MakeModelSelector(
        SpecOver(source, worker), {.on_select = [&](const std::string& ref) { picked.push_back(ref); }},
        theme);

    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("loading") != std::string::npos);
    source.Release();
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("gamma") != std::string::npos;
    }));
    const std::string frame = minimal::testing::RenderFrame(selector, 80, 24);
    CHECK(frame.find("off (untagged)") != std::string::npos);
    CHECK(frame.find("alpha") != std::string::npos);

    minimal::testing::SendEvent(selector, ftxui::Event::Return);  // the leading row
    REQUIRE(picked.size() == 1);
    CHECK(picked[0] == "<unset>");
    minimal::testing::SendEvent(selector, ftxui::Event::ArrowDown);  // onto the "main" header...
    (void)minimal::testing::RenderFrame(selector, 80, 24);  // ...which a frame walks past: alpha
    minimal::testing::SendEvent(selector, ftxui::Event::Return);
    REQUIRE(picked.size() == 2);
    CHECK(picked[1] == "main/alpha");
}

TEST_CASE("the model selector marks the model in use; its hints keep off the border",
          "[model_selector]") {
    Source source;
    client::plugins::TaskWorker worker("test");  // after `source`: joined first
    const auto theme = TestTheme();
    auto spec = SpecOver(source, worker);
    spec.current_ref = "main/alpha";
    auto selector = client::ui_kit::MakeModelSelector(std::move(spec), {}, theme);
    source.Release();
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("gamma") != std::string::npos;
    }));
    const std::string frame = minimal::testing::RenderFrame(selector, 80, 24);
    CHECK(frame.find("alpha  (current)") != std::string::npos);
    CHECK(frame.find("gamma  (current)") == std::string::npos);

    // Narrow enough to wrap the hint line: every line keeps a blank column
    // inside each border.
    const std::string narrow = minimal::testing::RenderFrame(selector, 30, 24);
    INFO(narrow);
    CHECK(narrow.find("│r") == std::string::npos);
    CHECK(narrow.find("│c") == std::string::npos);
    CHECK(narrow.find("e│") == std::string::npos);
}

TEST_CASE("the model selector shows why the list failed, and ctrl+r refreshes discovery",
          "[model_selector]") {
    Source source;
    client::plugins::TaskWorker worker("test");  // after `source`: joined first
    const auto theme = TestTheme();
    auto selector = client::ui_kit::MakeModelSelector(SpecOver(source, worker), {}, theme);
    source.Release(/*fail=*/true);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("the server is away") !=
               std::string::npos;
    }));
    minimal::testing::SendEvent(selector, ftxui::Event::CtrlR);
    REQUIRE(Eventually([&] { return source.refreshes().size() == 2; }));
    CHECK(source.refreshes() == std::vector<bool>{false, true});
}

TEST_CASE("the model selector offers a typed ref the list does not have", "[model_selector]") {
    Source source;
    client::plugins::TaskWorker worker("test");  // after `source`: joined first
    source.Release();
    std::vector<std::string> picked;
    const auto theme = TestTheme();
    auto spec = SpecOver(source, worker);
    spec.allow_custom = true;
    auto selector = client::ui_kit::MakeModelSelector(
        spec, {.on_select = [&](const std::string& ref) { picked.push_back(ref); }}, theme);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("gamma") != std::string::npos;
    }));
    for (const char c : std::string("main/zeta")) {
        minimal::testing::SendEvent(selector, ftxui::Event::Character(c));
    }
    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("use 'main/zeta'") != std::string::npos);
    minimal::testing::SendEvent(selector, ftxui::Event::ArrowDown);  // past the leading row
    minimal::testing::SendEvent(selector, ftxui::Event::Return);
    REQUIRE(picked.size() == 1);
    CHECK(picked[0] == "main/zeta");

    // A listed ref typed in full is not offered twice.
    for (int i = 0; i < 4; ++i) minimal::testing::SendEvent(selector, ftxui::Event::Backspace);
    for (const char c : std::string("beta")) {
        minimal::testing::SendEvent(selector, ftxui::Event::Character(c));
    }
    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("use '") == std::string::npos);
}

TEST_CASE("a model selector dropped while its fetch is out never waits on it",
          "[model_selector]") {
    // The UI-freeze shape: a discovery refresh (seconds) in flight when the
    // modal is dropped on the UI thread. The drop returns at once; the
    // fetch finishes on the caller's worker into state nobody shows.
    Source source;
    std::atomic<int> redraws{0};
    {
        client::plugins::TaskWorker worker("test");
        const auto theme = TestTheme();
        auto spec = SpecOver(source, worker);
        spec.redraw = [&] { ++redraws; };
        auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
        REQUIRE(Eventually([&] { return source.refreshes().size() == 1; }));
        const auto before = std::chrono::steady_clock::now();
        selector.reset();  // the fetch is still blocked in Source::Fetch
        CHECK(std::chrono::steady_clock::now() - before < 200ms);
        source.Release();  // the worker's join (end of scope) then finishes
    }
    CHECK(redraws.load() == 1);
}

TEST_CASE("a model selector without a worker says so", "[model_selector]") {
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    spec.fetch = [](bool, std::string&) { return std::optional<v1::ListModelsResponse>(); };
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("no worker") != std::string::npos);
}

TEST_CASE("a default row is offered only when the server names a default, and names it",
          "[model_selector]") {
    const auto theme = TestTheme();
    client::plugins::TaskWorker worker("test");
    for (const bool has_default : {true, false}) {
        INFO("has_default " << has_default);
        client::ModelSelectorSpec spec;
        spec.fetch = [has_default](bool, std::string&) {
            auto response = Models({"main/alpha", "main/beta"});
            if (has_default) response.set_default_model("main/beta");
            return std::optional<v1::ListModelsResponse>(response);
        };
        PostOn(spec, worker);
        spec.leading_row_id = "<default>";
        spec.leading_row_is_default = true;
        std::vector<std::string> picked;
        auto selector = client::ui_kit::MakeModelSelector(
            spec, {.on_select = [&](const std::string& ref) { picked.push_back(ref); }}, theme);
        REQUIRE(Eventually([&] {
            return minimal::testing::RenderFrame(selector, 80, 24).find("beta") != std::string::npos;
        }));
        const std::string frame = minimal::testing::RenderFrame(selector, 80, 24);
        CHECK((frame.find("default (main/beta)") != std::string::npos) == has_default);
        CHECK((frame.find("default (") != std::string::npos) == has_default);
        minimal::testing::SendEvent(selector, ftxui::Event::Return);
        if (has_default) {
            CHECK(picked == std::vector<std::string>{"<default>"});
        }
    }
}

TEST_CASE("a model selector asked for names answers the provider's model name, typed names too",
          "[model_selector]") {
    const auto theme = TestTheme();
    client::plugins::TaskWorker worker("test");
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [](bool, std::string&) {
        v1::ListModelsResponse response;
        auto* listed = response.add_models();
        listed->set_ref("gw/fast");
        listed->set_model_name("vendor-fast-2025");   // what the provider is sent
        response.add_models()->set_ref("gw/plain");     // an older server: no name
        return std::optional<v1::ListModelsResponse>(response);
    };
    spec.allow_custom = true;
    spec.choose_model_name = true;
    std::vector<std::string> picked;
    auto selector = client::ui_kit::MakeModelSelector(
        spec, {.on_select = [&](const std::string& name) { picked.push_back(name); }}, theme);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("plain") != std::string::npos;
    }));
    minimal::testing::SendEvent(selector, ftxui::Event::Return);   // gw/fast
    minimal::testing::SendEvent(selector, ftxui::Event::ArrowDown);
    (void)minimal::testing::RenderFrame(selector, 80, 24);
    minimal::testing::SendEvent(selector, ftxui::Event::Return);   // gw/plain
    for (const char c : std::string("my-model")) {
        minimal::testing::SendEvent(selector, ftxui::Event::Character(c));
    }
    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("use 'my-model'") != std::string::npos);
    minimal::testing::SendEvent(selector, ftxui::Event::Return);
    CHECK(picked == std::vector<std::string>{"vendor-fast-2025", "plain", "my-model"});
}

TEST_CASE("a model selector asked for names marks the current name and offers no twin of it",
          "[model_selector]") {
    const auto theme = TestTheme();
    client::plugins::TaskWorker worker("test");
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [](bool, std::string&) {
        v1::ListModelsResponse response;
        auto* listed = response.add_models();
        listed->set_ref("gw/fast");
        listed->set_model_name("vendor-fast-2025");
        response.add_models()->set_ref("gw/plain");
        return std::optional<v1::ListModelsResponse>(response);
    };
    spec.allow_custom = true;
    spec.choose_model_name = true;
    spec.current_ref = "vendor-fast-2025";   // a name, in this mode
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    std::string frame;
    REQUIRE(Eventually([&] {
        frame = minimal::testing::RenderFrame(selector, 80, 24);
        return frame.find("plain") != std::string::npos;
    }));
    CHECK(frame.find("(current)") != std::string::npos);
    // A listed model's own name typed is that row, not a custom one.
    for (const char c : std::string("plain")) {
        minimal::testing::SendEvent(selector, ftxui::Event::Character(c));
    }
    CHECK(minimal::testing::RenderFrame(selector, 80, 24).find("use 'plain'") == std::string::npos);
}

namespace {

// Each fetch parks until released by index; the n-th answers `n` models.
class GatedSource {
public:
    std::optional<v1::ListModelsResponse> Fetch(bool, std::string&) {
        std::unique_lock<std::mutex> lock(mtx_);
        const std::size_t index = calls_++;
        cv_.notify_all();
        cv_.wait_for(lock, 5s, [&] { return released_ > index; });
        if (index == 0) return Models({"old/first"});
        return Models({"new/second"});
    }
    void Release(std::size_t through) {
        std::lock_guard<std::mutex> lock(mtx_);
        released_ = std::max(released_, through + 1);
        cv_.notify_all();
    }
    bool WaitCalled(std::size_t index) {
        std::unique_lock<std::mutex> lock(mtx_);
        return cv_.wait_for(lock, 5s, [&] { return calls_ > index; });
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    std::size_t calls_ = 0;
    std::size_t released_ = 0;
};

}  // namespace

TEST_CASE("a model selector drops an older fetch's answer while a newer one is out",
          "[model_selector][regression]") {
    GatedSource source;
    client::plugins::TaskWorker worker("test");  // after `source`: joined first
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [&source](bool refresh, std::string& error) { return source.Fetch(refresh, error); };
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    REQUIRE(source.WaitCalled(0));                              // the first fetch, parked
    minimal::testing::SendEvent(selector, ftxui::Event::CtrlR);    // a refresh behind it
    source.Release(0);
    REQUIRE(source.WaitCalled(1));  // the first answer has been handled
    const std::string frame = minimal::testing::RenderFrame(selector, 80, 24);
    CHECK(frame.find("loading") != std::string::npos);
    CHECK(frame.find("old/first") == std::string::npos);
    CHECK(frame.find("first") == std::string::npos);
    source.Release(1);
    CHECK(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("second") != std::string::npos;
    }));
}

TEST_CASE("a model selector whose fetch throws shows the error, not loading for good",
          "[model_selector][regression]") {
    client::plugins::TaskWorker worker("test");
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [](bool, std::string&) -> std::optional<v1::ListModelsResponse> {
        throw std::runtime_error("catalog exploded");
    };
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    CHECK(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("catalog exploded") !=
               std::string::npos;
    }));
}

TEST_CASE("a model selector offers only a well-formed custom ref, and matches listed refs in any case",
          "[model_selector][regression]") {
    Source source;
    client::plugins::TaskWorker worker("test");
    source.Release();
    const auto theme = TestTheme();
    auto spec = SpecOver(source, worker);
    spec.allow_custom = true;
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("gamma") != std::string::npos;
    }));
    const auto typed = [&](const std::string& text) {
        for (int i = 0; i < 16; ++i) minimal::testing::SendEvent(selector, ftxui::Event::Backspace);
        for (const char c : text) minimal::testing::SendEvent(selector, ftxui::Event::Character(c));
        return minimal::testing::RenderFrame(selector, 80, 24);
    };
    CHECK(typed("/").find("use '") == std::string::npos);
    CHECK(typed("/foo").find("use '") == std::string::npos);
    CHECK(typed("foo/").find("use '") == std::string::npos);
    CHECK(typed("Main/Beta").find("use '") == std::string::npos);  // that is main/beta
    CHECK(typed("foo/bar").find("use 'foo/bar'") != std::string::npos);
}

TEST_CASE("a model selector whose fetch throws a non-exception shows an error too",
          "[model_selector][regression]") {
    client::plugins::TaskWorker worker("test");
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [](bool, std::string&) -> std::optional<v1::ListModelsResponse> { throw 42; };
    auto selector = client::ui_kit::MakeModelSelector(spec, {}, theme);
    CHECK(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("could not be fetched") !=
               std::string::npos;
    }));
}

TEST_CASE("an open model selector lists again when the catalog changes, never refreshing",
          "[model_selector][fluid_metadata]") {
    std::mutex mtx;
    std::vector<bool> calls;
    v1::ListModelsResponse answer = Models({"main/alpha"});
    std::atomic<std::uint64_t> generation{4};
    client::plugins::TaskWorker worker("test");  // after what it reads: joined first
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [&](bool refresh, std::string&) -> std::optional<v1::ListModelsResponse> {
        std::lock_guard<std::mutex> lock(mtx);
        calls.push_back(refresh);
        return answer;
    };
    spec.catalog_generation = [&] { return generation.load(); };
    auto selector = client::ui_kit::MakeModelSelector(std::move(spec), {}, theme);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("alpha") != std::string::npos;
    }));
    // Frames with the catalog unchanged fetch nothing more.
    for (int i = 0; i < 3; ++i) (void)minimal::testing::RenderFrame(selector, 80, 24);
    {
        std::lock_guard<std::mutex> lock(mtx);
        CHECK(calls.size() == 1);
        answer = Models({"main/alpha", "main/apex"});
    }
    generation = 5;  // a refresh landed on the server
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("apex") != std::string::npos;
    }));
    std::lock_guard<std::mutex> lock(mtx);
    // One re-list, and a plain one: the catalog already changed, so asking
    // for a discovery refresh would only fetch it all again.
    CHECK(calls == std::vector<bool>{false, false});
}

TEST_CASE("a catalog change's re-list that fails keeps the list shown, with no error",
          "[model_selector][fluid_metadata]") {
    std::mutex mtx;
    int calls = 0;
    bool fail = false;
    std::atomic<std::uint64_t> generation{1};
    client::plugins::TaskWorker worker("test");  // after what it reads: joined first
    const auto theme = TestTheme();
    client::ModelSelectorSpec spec;
    PostOn(spec, worker);
    spec.fetch = [&](bool, std::string& error) -> std::optional<v1::ListModelsResponse> {
        std::lock_guard<std::mutex> lock(mtx);
        ++calls;
        if (fail) {
            error = "the server is away";
            return std::nullopt;
        }
        return Models({"main/alpha"});
    };
    spec.catalog_generation = [&] { return generation.load(); };
    auto selector = client::ui_kit::MakeModelSelector(std::move(spec), {}, theme);
    REQUIRE(Eventually([&] {
        return minimal::testing::RenderFrame(selector, 80, 24).find("alpha") != std::string::npos;
    }));
    {
        std::lock_guard<std::mutex> lock(mtx);
        fail = true;
    }
    generation = 2;
    (void)minimal::testing::RenderFrame(selector, 80, 24);  // the re-list goes out
    // One worker, in order: this runs once the re-list's outcome is in.
    auto drained = std::make_shared<std::promise<void>>();
    auto done = drained->get_future();
    worker.Post([drained] { drained->set_value(); });
    REQUIRE(done.wait_for(30s) == std::future_status::ready);
    {
        std::lock_guard<std::mutex> lock(mtx);
        CHECK(calls == 2);
    }
    const std::string frame = minimal::testing::RenderFrame(selector, 80, 24);
    INFO(frame);
    CHECK(frame.find("alpha") != std::string::npos);
    CHECK(frame.find("the server is away") == std::string::npos);
    CHECK(frame.find("loading") == std::string::npos);
}
