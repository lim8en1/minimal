// session-export (compiled in directly, the bundled-plugin pattern): the
// renderer's filters and start points, the paged read back into one ascending
// transcript, and where a typed path lands.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "widget_kit_fixture.hpp"
#include "export_method.hpp"
#include "export_render.hpp"
#include "export_view.hpp"
#include "transcript_fetch.hpp"
#include "minimal/v1/session_service.pb.h"

using namespace minimal::session_export;
namespace v1 = minimal::v1;
namespace plugins = minimal::client::plugins;

namespace {

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

v1::StoredMessage UserText(std::int64_t seq, const std::string& text) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(v1::ROLE_USER);
    stored.mutable_message()->add_content()->mutable_text()->set_text(text);
    return stored;
}

// An assistant turn: thinking, text, then a tool call.
v1::StoredMessage AssistantTurn(std::int64_t seq, const std::string& text) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.set_model("local/test-model");
    auto* message = stored.mutable_message();
    message->set_role(v1::ROLE_ASSISTANT);
    message->add_content()->mutable_thinking()->set_text("pondering " + text);
    message->add_content()->mutable_text()->set_text(text);
    auto* use = message->add_content()->mutable_tool_use();
    use->set_id("t" + std::to_string(seq));
    use->set_name("bash");
    (*use->mutable_input()->mutable_fields())["command"].set_string_value("ls");
    return stored;
}

// The user turn carrying only a tool result.
v1::StoredMessage ToolResult(std::int64_t seq, const std::string& output) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(v1::ROLE_USER);
    auto* result = stored.mutable_message()->add_content()->mutable_tool_result();
    result->set_tool_use_id("t" + std::to_string(seq - 1));
    result->add_content()->mutable_text()->set_text(output);
    return stored;
}

v1::CompactionEvent Compaction(std::int64_t at, std::int64_t boundary, const std::string& summary,
                               bool skipped = false) {
    v1::CompactionEvent event;
    event.set_at_seq(at);
    event.set_boundary_seq(boundary);
    event.set_folded_messages(boundary + 1);
    event.set_summary(summary);
    event.set_trigger("manual");
    event.set_skipped(skipped);
    return event;
}

Transcript Sample() {
    Transcript transcript;
    transcript.messages = {UserText(0, "first question"), AssistantTurn(1, "first answer"),
                           ToolResult(2, "file-a"), UserText(3, "second question"),
                           AssistantTurn(4, "second answer"), ToolResult(5, "file-b")};
    transcript.compactions = {Compaction(2, 1, "skipped one", /*skipped=*/true),
                              Compaction(3, 2, "## Summary\nthe first exchange, folded")};
    return transcript;
}

}  // namespace

TEST_CASE("session-export: thinking and tool calls follow their checkboxes",
          "[session_export]") {
    const Transcript transcript = Sample();
    ExportOptions options;
    options.session_id = "abc";

    options.thinking = false;
    options.tools = ToolCalls::kFull;
    std::string doc = Render(transcript, options).document;
    CHECK(Contains(doc, "# Session abc"));
    CHECK(Contains(doc, "first answer"));
    CHECK_FALSE(Contains(doc, "pondering"));
    CHECK(Contains(doc, "Tool call: bash"));
    CHECK(Contains(doc, "\"command\": \"ls\""));
    CHECK(Contains(doc, "file-a"));
    CHECK(Contains(doc, "local/test-model"));
    CHECK(Contains(doc, "## Tool\n"));  // a tool-results-only turn is not the user's

    options.thinking = true;
    options.tools = ToolCalls::kNone;
    const Rendered filtered = Render(transcript, options);
    doc = filtered.document;
    CHECK(Contains(doc, "pondering first answer"));
    CHECK_FALSE(Contains(doc, "Tool call"));
    CHECK_FALSE(Contains(doc, "file-a"));
    // The tool-result-only user turns had nothing else: gone, heading and all.
    CHECK(filtered.messages == 4);
}

TEST_CASE("session-export: redacted thinking shows a placeholder, empty thinking nothing",
          "[session_export]") {
    v1::StoredMessage stored;
    stored.set_seq(0);
    auto* message = stored.mutable_message();
    message->set_role(v1::ROLE_ASSISTANT);
    message->add_content()->mutable_thinking()->set_redacted(true);
    message->add_content()->mutable_text()->set_text("the answer");
    Transcript transcript;
    transcript.messages = {stored};
    ExportOptions options;
    options.session_id = "abc";
    options.thinking = true;
    CHECK(Contains(Render(transcript, options).document, "(redacted)"));

    // No text and not redacted: a block that never got any, left out.
    message->mutable_content(0)->mutable_thinking()->set_redacted(false);
    transcript.messages = {stored};
    const std::string doc = Render(transcript, options).document;
    CHECK_FALSE(Contains(doc, "(redacted)"));
    CHECK_FALSE(Contains(doc, "Thinking"));
}

TEST_CASE("session-export: a compaction start writes its summary, then what followed it",
          "[session_export]") {
    const Transcript transcript = Sample();
    ExportOptions options;
    options.compaction = 1;  // the real one; boundary_seq 2
    const Rendered rendered = Render(transcript, options);
    const std::string& doc = rendered.document;
    CHECK(Contains(doc, "Summary (compacted"));
    CHECK(Contains(doc, "the first exchange, folded"));
    CHECK_FALSE(Contains(doc, "first question"));
    CHECK_FALSE(Contains(doc, "file-a"));
    CHECK(Contains(doc, "second question"));
    CHECK(doc.find("the first exchange") < doc.find("second question"));
    CHECK(rendered.messages == 3);
}

TEST_CASE("session-export: a compaction's token figures are marked as estimates",
          "[session_export][compaction]") {
    Transcript transcript = Sample();
    auto& compaction = transcript.compactions[1];
    compaction.set_tokens_before(118'000);
    compaction.set_tokens_after(40'000);
    compaction.set_reported_tokens_before(110'000);
    const std::string figures = "~118k -> ~40k tokens (estimated; last reported 110k)";

    ExportOptions options;
    options.compaction = 1;
    CHECK(Contains(Render(transcript, options).document, figures));

    const auto points = BuildStartPoints(transcript);
    REQUIRE(points.size() == 2);
    CHECK(Contains(points[1].label, figures));
}

TEST_CASE("session-export: start points skip compactions that folded nothing",
          "[session_export]") {
    const auto points = BuildStartPoints(Sample());
    REQUIRE(points.size() == 2);
    CHECK_FALSE(points[0].compaction.has_value());
    CHECK(Contains(points[0].label, "from start"));
    CHECK(Contains(points[0].label, "first question"));
    REQUIRE(points[1].compaction.has_value());
    CHECK(*points[1].compaction == 1);
    CHECK(Contains(points[1].label, "manual"));
    // The preview is the summary's first real line, markup stripped.
    CHECK(Contains(points[1].label, "Summary"));
    CHECK_FALSE(Contains(points[1].label, "##"));
}

TEST_CASE("session-export: .txt is plain text with the same content", "[session_export]") {
    ExportOptions options;
    options.thinking = true;
    options.plain_text = true;
    options.session_id = "abc";
    const std::string doc = Render(Sample(), options).document;
    CHECK(Contains(doc, "=== User"));
    CHECK(Contains(doc, "[thinking]"));
    CHECK(Contains(doc, "[Tool call: bash]"));
    CHECK(Contains(doc, "    file-a"));
    CHECK_FALSE(Contains(doc, "```"));
    CHECK_FALSE(Contains(doc, "## "));
    CHECK_FALSE(Contains(doc, "**"));

    CHECK(IsPlainText("/tmp/x.TXT"));
    CHECK_FALSE(IsPlainText("/tmp/x.md"));
    CHECK_FALSE(IsPlainText("/tmp/x"));
}

TEST_CASE("session-export: a notice the server wrote is headed System, not User",
          "[session_export][regression]") {
    Transcript transcript;
    transcript.messages = {UserText(0, "go"),
                           UserText(1, "<turn-end>the turn stopped: budget</turn-end>")};
    ExportOptions options;
    options.plain_text = true;
    options.session_id = "abc";
    const std::string doc = Render(transcript, options).document;
    CHECK(Contains(doc, "=== User ===\n"));
    CHECK(Contains(doc, "=== System ===\n"));
    // Its body, as the chat shows it: not the tags that frame it.
    CHECK(Contains(doc, "the turn stopped: budget"));
    CHECK_FALSE(Contains(doc, "<turn-end>"));
}

TEST_CASE("session-export: a task another session sent is headed by its sender",
          "[session_export][regression]") {
    Transcript transcript;
    auto task = UserText(0, "map the callers\n\n(Budget: 12 rounds)");
    task.set_sent_by_session_id("s-abcdef123456");
    transcript.messages = {task};
    ExportOptions options;
    options.session_id = "child";
    const std::string doc = Render(transcript, options).document;
    INFO(doc);
    CHECK(Contains(doc, "## Task from s-abcdef\n\nmap the callers\n"));
    CHECK_FALSE(Contains(doc, "(Budget:"));
    CHECK_FALSE(Contains(doc, "## User"));
}

TEST_CASE("session-export: a start point keeps a line's own leading characters",
          "[session_export]") {
    Transcript transcript;
    transcript.messages = {UserText(0, "-5 degrees and **bold**")};
    CHECK(BuildStartPoints(transcript)[0].label == "from start  ·  -5 degrees and **bold**");
    transcript.messages = {UserText(0, "> - # quoted heading")};
    CHECK(BuildStartPoints(transcript)[0].label == "from start  ·  quoted heading");
}

TEST_CASE("session-export: a delivered signal is labelled as the chat labels it",
          "[session_export][signal]") {
    // It was exported raw: a "User" message showing the <signal ...> frame,
    // its body still escaped.
    Transcript transcript;
    transcript.messages = {
        UserText(0, "go"),
        UserText(1, "<signal source=\"scheduler\" signal=\"prompt\" schedule=\"sch-1\">\n"
                    "check &lt;status> &amp; report\n</signal>"),
        UserText(2, "<signal source=\"scheduler\" signal=\"cancelled\"></signal>"),
        UserText(3, "<signal source=\"x\">\nunclosed")};
    ExportOptions options;
    options.session_id = "abc";
    const std::string markdown = Render(transcript, options).document;
    INFO(markdown);
    CHECK(Contains(markdown, "## Signal\n\n**↯ scheduler · prompt** · schedule sch-1\n\n"
                             "check <status> & report\n"));
    CHECK(Contains(markdown, "## Signal\n\n**↯ scheduler · cancelled**\n"));
    CHECK_FALSE(Contains(markdown, "<signal source=\"scheduler\""));
    // A frame that does not parse stays the text it was stored as.
    CHECK(Contains(markdown, "## User\n\n<signal source=\"x\">\nunclosed"));

    // The start point previews the first message by what it says.
    Transcript fired;
    fired.messages = {transcript.messages[1]};
    const auto points = BuildStartPoints(fired);
    REQUIRE_FALSE(points.empty());
    CHECK(points[0].label == "from start  ·  check <status> & report");

    options.plain_text = true;
    const std::string plain = Render(transcript, options).document;
    INFO(plain);
    CHECK(Contains(plain, "=== Signal ===\n\n↯ scheduler · prompt · schedule sch-1\n"
                          "check <status> & report\n"));
    CHECK_FALSE(Contains(plain, "**"));
}

TEST_CASE("session-export: a fence outgrows the backticks inside it", "[session_export]") {
    Transcript transcript;
    transcript.messages = {ToolResult(1, "has ``` inside and ```` too")};
    const std::string doc = Render(transcript, ExportOptions{}).document;
    CHECK(Contains(doc, "`````\nhas ``` inside"));
}

namespace {

// A transcript served in pages of `page_size`, newest first, each with the
// compactions whose at_seq falls inside it -- the server's contract.
class PagedApi final : public plugins::ClientApi {
public:
    Transcript whole;
    int page_size = 2;
    int calls = 0;
    int fail_on_call = -1;
    bool pruned = false;         // a run record: purged, every page empty
    bool empty_more = false;     // a broken server: an empty page that says more follows

    std::optional<MessagePage> GetMessages(const std::string&, std::optional<std::int64_t> before,
                                           int limit) override {
        if (calls++ == fail_on_call) return std::nullopt;
        MessagePage page;
        if (pruned || (empty_more && before)) {
            page.pruned = pruned;
            page.has_more = empty_more;
            return page;
        }
        for (auto it = whole.messages.rbegin(); it != whole.messages.rend(); ++it) {
            if (before && it->seq() >= *before) continue;
            if (static_cast<int>(page.messages.size()) == std::min(page_size, limit)) {
                page.has_more = true;
                break;
            }
            page.messages.push_back(*it);
        }
        for (const auto& compaction : whole.compactions) {
            for (const auto& stored : page.messages) {
                if (stored.seq() == compaction.at_seq()) page.compactions.push_back(compaction);
            }
        }
        return page;
    }

    std::optional<std::string> PluginCall(const std::string&, const std::string&,
                                          const std::string&) override {
        return std::nullopt;
    }
    std::optional<v1::ListModelsResponse> ListModels(bool, std::string*) override {
        return std::nullopt;
    }
    std::optional<v1::ListAgentPresetsResponse> ListAgentPresets(std::string*) override {
        return std::nullopt;
    }
    std::optional<v1::ListSessionsResponse> ListSessions(const SessionQuery&,
                                                         std::string*) override {
        return std::nullopt;
    }
    bool DeleteSession(const std::string&, std::string*) override { return false; }
    minimal::client::SubscribeOutcome PluginSubscribe(
        const std::string&, const std::string&, const std::string&,
        const std::function<bool(const std::string&)>&) override {
        return minimal::client::SubscribeOutcome::kError;
    }
};

}  // namespace

namespace {

// The host the modal sees: which views it closed, and the focused session.
class ModalHost final : public plugins::HostUi, public plugins::FocusProvider {
public:
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string& id) override {
        std::lock_guard<std::mutex> lock(mu);
        closed.push_back(id);
    }
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }
    std::string FocusedSessionId() const override { return "01EXPORTEDSESSION"; }
    std::vector<plugins::TabInfo> Tabs() const override { return {}; }

    std::vector<std::string> Closed() {
        std::lock_guard<std::mutex> lock(mu);
        return closed;
    }

private:
    std::mutex mu;
    std::vector<std::string> closed;
};

template <typename Pred>
bool Eventually(Pred pred) {
    for (int i = 0; i < 1000; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// The frame's line holding `needle` ("" when none).
std::string LineWith(const std::string& frame, const std::string& needle) {
    std::istringstream lines(frame);
    for (std::string line; std::getline(lines, line);) {
        if (line.find(needle) != std::string::npos) return line;
    }
    return "";
}

}  // namespace

TEST_CASE("session-export modal: a long path keeps its ends marked; once written, a key closes it",
          "[session_export]") {
    PagedApi api;
    api.whole = Sample();
    api.page_size = 10;
    ModalHost host;
    const minimal::testing::TempDir temp;
    // Longer than the modal's field: the default name lands in it.
    const auto dir = temp.path() / std::string(60, 'd');
    std::filesystem::create_directories(dir);
    ExportView view(&api, &host, &host, &minimal_test::CoreWidgetKit(), dir);
    view.OnShow();
    const auto modal = view.component();
    const auto frame = [&] { return minimal::testing::RenderFrame(modal, 70, 30); };
    REQUIRE(Eventually([&] {
        const std::string f = frame();
        return f.find("waiting for the transcript") == std::string::npos &&
               f.find("reading the transcript") == std::string::npos;
    }));

    // The cursor at the end of a path wider than the field: its tail shows,
    // and a "…" says the start is cut -- never a path cut mid-word.
    std::string field = LineWith(frame(), ".md");
    REQUIRE_FALSE(field.empty());
    REQUIRE(field.find("…") != std::string::npos);
    CHECK(field.find("…") < field.find(".md"));
    // Moved to the start, the start shows, the tail is the one marked.
    for (int i = 0; i < 200; ++i) minimal::testing::SendEvent(modal, ftxui::Event::ArrowLeft);
    field = LineWith(frame(), temp.path().string().substr(0, 12));
    REQUIRE_FALSE(field.empty());
    CHECK(field.find("…") != std::string::npos);
    CHECK(field.find(".md") == std::string::npos);
    minimal::testing::SendEvent(modal, ftxui::Event::End);

    REQUIRE(minimal::testing::SendEvent(modal, ftxui::Event::Return));
    REQUIRE(Eventually([&] { return frame().find("exported ") != std::string::npos; }));
    CHECK(frame().find("any key: close") != std::string::npos);
    // The outcome names the whole path, wrapped rather than cut at the
    // frame's edge: its lines, joined, hold the written file's name.
    {
        std::string name;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            name = entry.path().filename().string();
        }
        REQUIRE_FALSE(name.empty());
        const std::string shown = frame();
        std::string joined;
        const std::string border = "│";
        for (std::size_t at = shown.find("exported "); at != std::string::npos;) {
            const std::size_t end = shown.find('\n', at);
            std::string line = shown.substr(at, end == std::string::npos ? end : end - at);
            if (line.find("─") != std::string::npos) break;   // the rule under it
            // Inside the frame's borders, without its padding.
            if (const auto right = line.rfind(border); right != std::string::npos) {
                line.erase(right);
            }
            if (const auto left = line.find(border); left != std::string::npos) {
                line.erase(0, left + border.size());
            }
            const auto first = line.find_first_not_of(' ');
            const auto last = line.find_last_not_of(' ');
            if (first != std::string::npos) joined += line.substr(first, last - first + 1);
            at = end == std::string::npos ? end : end + 1;
        }
        CHECK(joined.find(name) != std::string::npos);
    }
    // The next key closes it -- and is not typed into the file name.
    CHECK(minimal::testing::SendEvent(modal, ftxui::Event::Character("x")));
    CHECK(host.Closed() == std::vector<std::string>{kExportViewId});
    CHECK(frame().find(".mdx") == std::string::npos);
    std::size_t written = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        (void)entry;
        ++written;
    }
    CHECK(written == 1);
}

TEST_CASE("session-export: the paged read comes back whole and ascending", "[session_export]") {
    PagedApi api;
    api.whole = Sample();
    const auto transcript = FetchTranscript(api, "abc");
    REQUIRE(transcript.has_value());
    CHECK(api.calls == 3);
    REQUIRE(transcript->messages.size() == 6);
    for (std::size_t i = 0; i < transcript->messages.size(); ++i) {
        CHECK(transcript->messages[i].seq() == static_cast<std::int64_t>(i));
    }
    REQUIRE(transcript->compactions.size() == 2);
    CHECK(transcript->compactions[0].at_seq() == 2);
    CHECK(transcript->compactions[1].at_seq() == 3);
}

TEST_CASE("session-export: a purged run record is refused, not exported empty",
          "[session_export][method]") {
    PagedApi api;
    api.pruned = true;
    const auto transcript = FetchTranscript(api, "abc");
    REQUIRE(transcript.has_value());
    CHECK(transcript->pruned);
    ExportMethod method(&api);
    CHECK_THROWS_WITH(method.Call(R"({"session_id": "abc"})"),
                      Catch::Matchers::ContainsSubstring("its transcript was purged"));
}

TEST_CASE("session-export: an empty page that says more follows is not a whole read",
          "[session_export]") {
    PagedApi api;
    api.whole = Sample();
    api.empty_more = true;   // the second page comes back empty, has_more set
    CHECK_FALSE(FetchTranscript(api, "abc").has_value());
}

TEST_CASE("session-export modal: a purged session says so, and Enter keeps the reason",
          "[session_export]") {
    PagedApi api;
    api.pruned = true;
    ModalHost host;
    const minimal::testing::TempDir temp;
    ExportView view(&api, &host, &host, &minimal_test::CoreWidgetKit(), temp.path());
    view.OnShow();
    const auto modal = view.component();
    const auto frame = [&] { return minimal::testing::RenderFrame(modal, 100, 30); };
    REQUIRE(Eventually([&] { return frame().find("transcript was purged") != std::string::npos; }));
    REQUIRE(minimal::testing::SendEvent(modal, ftxui::Event::Return));
    CHECK(frame().find("transcript was purged") != std::string::npos);
    CHECK(frame().find("has not loaded yet") == std::string::npos);
}

TEST_CASE("session-export: a failed page fails the whole read", "[session_export]") {
    PagedApi api;
    api.whole = Sample();
    api.fail_on_call = 1;
    CHECK_FALSE(FetchTranscript(api, "abc").has_value());
}

TEST_CASE("session-export: where a typed path lands", "[session_export]") {
    const std::filesystem::path start = "/work/project";
    CHECK(ResolvePath("  ", start).empty());
    CHECK(ResolvePath("out.md", start) == "/work/project/out.md");
    CHECK(ResolvePath(" ../out.md ", start) == "/work/out.md");
    CHECK(ResolvePath("/abs/out.txt", start) == "/abs/out.txt");
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        CHECK(ResolvePath("~/out.md", start) ==
              (std::filesystem::path(home) / "out.md").lexically_normal());
    }

    const auto path = DefaultPath(start, "sess-1", 0);
    CHECK(path.parent_path() == start);
    CHECK(path.filename().string().starts_with("minimal-sess-1-"));
    CHECK(path.extension() == ".md");
}

TEST_CASE("session-export: the shell method's arguments, defaults and refusals",
          "[session_export][method]") {
    using minimal::plugins::PluginRefusal;
    const ExportRequest defaults = ParseExportRequest(R"({"session_id": "abc"})");
    CHECK(defaults.session_id == "abc");
    CHECK_FALSE(defaults.plain_text);
    CHECK_FALSE(defaults.thinking);
    CHECK(defaults.tools == ToolCalls::kFull);
    CHECK_FALSE(defaults.last.has_value());
    CHECK_FALSE(defaults.from_compaction);

    const ExportRequest all = ParseExportRequest(
        R"({"session_id": "abc", "format": "text", "include_thinking": true,
            "tools": "none", "from_compaction": true, "last": 20})");
    CHECK(all.plain_text);
    CHECK(all.thinking);
    CHECK(all.tools == ToolCalls::kNone);
    CHECK(all.last == std::optional<int>(20));
    CHECK(all.from_compaction);
    CHECK_FALSE(ParseExportRequest(R"({"session_id": "a", "format": "markdown"})").plain_text);

    // Each refusal names what is wrong.
    CHECK_THROWS_AS(ParseExportRequest("[]"), PluginRefusal);
    CHECK_THROWS_WITH(ParseExportRequest("{}"), Catch::Matchers::ContainsSubstring("session_id"));
    CHECK_THROWS_WITH(ParseExportRequest(R"({"session_id": ""})"),
                      Catch::Matchers::ContainsSubstring("session_id"));
    CHECK_THROWS_WITH(ParseExportRequest(R"({"session_id": "a", "format": "md"})"),
                      Catch::Matchers::ContainsSubstring("\"markdown\" or \"text\""));
    CHECK(ParseExportRequest(R"({"session_id": "a", "tools": "brief"})").tools ==
          ToolCalls::kBrief);
    CHECK_THROWS_WITH(ParseExportRequest(R"({"session_id": "a", "tools": false})"),
                      Catch::Matchers::ContainsSubstring("\"tools\""));
    // A retired or misspelt option is named, not ignored.
    CHECK_THROWS_WITH(ParseExportRequest(R"({"session_id": "a", "include_tools": false})"),
                      Catch::Matchers::ContainsSubstring("no option \"include_tools\""));
    for (const char* bad : {"0", "-3", "2.5", "\"10\"", "4294967296"}) {
        CHECK_THROWS_WITH(
            ParseExportRequest(std::string(R"({"session_id": "a", "last": )") + bad + "}"),
            Catch::Matchers::ContainsSubstring("\"last\""));
    }
}

TEST_CASE("session-export: from_compaction starts at the latest compaction, or the start",
          "[session_export][method]") {
    ExportRequest request;
    request.session_id = "abc";
    request.from_compaction = true;

    Transcript twice = Sample();
    twice.compactions.push_back(Compaction(5, 3, "the second fold"));
    CHECK(OptionsFor(request, twice).compaction == std::optional<std::size_t>(2));

    // The skipped one folded nothing: not a start.
    Transcript skipped_only = Sample();
    skipped_only.compactions.pop_back();
    CHECK_FALSE(OptionsFor(request, skipped_only).compaction.has_value());

    request.from_compaction = false;
    CHECK_FALSE(OptionsFor(request, twice).compaction.has_value());
}

TEST_CASE("session-export: the shell method prints the document the modal would write",
          "[session_export][method]") {
    PagedApi api;
    api.whole = Sample();
    ExportMethod method(&api);
    CHECK(method.name() == "export");

    const std::string doc =
        method.Call(R"({"session_id": "abc", "format": "text", "from_compaction": true})");
    ExportOptions options;
    options.session_id = "abc";
    options.plain_text = true;
    options.compaction = 1;
    CHECK(doc == Render(Sample(), options).document);
    CHECK(Contains(doc, "the first exchange, folded"));
    CHECK_FALSE(Contains(doc, "first question"));

    api.fail_on_call = api.calls;   // the next read fails
    CHECK_THROWS_WITH(method.Call(R"({"session_id": "abc"})"),
                      Catch::Matchers::ContainsSubstring("could not read session abc"));
}

namespace {

// A result carrying what the server stamps on it: a summary and a display.
v1::StoredMessage ToolResultWith(std::int64_t seq, const std::string& use_id,
                                 const nlohmann::json& display, bool is_error = false) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(v1::ROLE_USER);
    auto* result = stored.mutable_message()->add_content()->mutable_tool_result();
    result->set_tool_use_id(use_id);
    result->set_is_error(is_error);
    result->set_summary("the summary");
    if (!display.is_null()) result->set_display_json(display.dump());
    result->add_content()->mutable_text()->set_text("RESULT BODY");
    return stored;
}

// An assistant turn making the calls `uses` (id, tool name), in order.
v1::StoredMessage Calls(std::int64_t seq,
                        const std::vector<std::pair<std::string, std::string>>& uses) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    auto* message = stored.mutable_message();
    message->set_role(v1::ROLE_ASSISTANT);
    message->add_content()->mutable_text()->set_text("working on it");
    for (const auto& [id, name] : uses) {
        // A filtered-out thinking block between calls must not split their block.
        message->add_content()->mutable_thinking()->set_text("hmm");
        auto* use = message->add_content()->mutable_tool_use();
        use->set_id(id);
        use->set_name(name);
        (*use->mutable_input()->mutable_fields())["path"].set_string_value("in/" + id);
    }
    return stored;
}

}  // namespace

TEST_CASE("session-export: brief tool calls read like the chat's collapsed rows",
          "[session_export]") {
    const nlohmann::json diff = {
        {"kind", "diff"},
        {"path", "src/a.cpp"},
        {"hunks", {{{"old_start", 1}, {"old_count", 2}, {"new_start", 1}, {"new_count", 3},
                    {"lines", {{{"op", " "}, {"text", "x"}}, {{"op", "-"}, {"text", "y"}},
                               {{"op", "+"}, {"text", "z"}}, {{"op", "+"}, {"text", "w"}}}}}}}};
    const nlohmann::json process = {{"kind", "process"}, {"command", "make *test*\nsecond line"},
                                    {"exit_code", 2}, {"duration_ms", 16}};
    const nlohmann::json file = {{"kind", "file"},     {"path", "b.md"},
                                 {"start_line", 1},    {"end_line", 40},
                                 {"total_lines", 200}, {"lines", nlohmann::json::array()}};
    Transcript transcript;
    transcript.messages = {
        Calls(0, {{"e", "edit"}, {"b", "bash"}, {"r", "read"}, {"m", "mystery"}, {"p", "pending"}}),
        ToolResultWith(1, "e", diff), ToolResultWith(2, "b", process, /*is_error=*/true),
        ToolResultWith(3, "r", file), ToolResultWith(4, "m", nullptr),
        UserText(5, "thanks")};
    ExportOptions options;
    options.session_id = "abc";
    options.tools = ToolCalls::kBrief;
    options.plain_text = true;

    const Rendered rendered = Render(transcript, options);
    const std::string& doc = rendered.document;
    INFO(doc);
    CHECK(Contains(doc, "working on it\n\n"
                        "✓ edit src/a.cpp  +2 -1\n"
                        "✗ bash $ make *test* … +1 line  exit 2  16ms\n"
                        "✓ read b.md  lines 1–40 of 200\n"
                        "✓ mystery the summary\n"           // no display: the call's summary
                        "○ pending {\"path\":\"in/p\"}\n"));  // no result yet: the input
    CHECK_FALSE(Contains(doc, "RESULT BODY"));
    CHECK_FALSE(Contains(doc, "second line"));   // a command's first line, as the chat shows it
    // The result-only turns said everything at the calls: gone.
    CHECK(rendered.messages == 2);
    CHECK_FALSE(Contains(doc, "=== Tool"));

    // Markdown: the run of lines is one fence, so the `*` stays literal.
    options.plain_text = false;
    CHECK(Contains(Render(transcript, options).document,
                   "```\n✓ edit src/a.cpp  +2 -1\n"
                   "✗ bash $ make *test* … +1 line  exit 2  16ms\n"));
}

TEST_CASE("session-export: a brief result whose call was cut off stands on its own",
          "[session_export]") {
    Transcript transcript;
    transcript.messages = {Calls(0, {{"b", "bash"}}),
                           ToolResultWith(1, "b", {{"kind", "process"},
                                                   {"command", "ls"},
                                                   {"exit_code", 0}})};
    ExportOptions options;
    options.tools = ToolCalls::kBrief;
    options.plain_text = true;

    // The read began at the result: no call to name it -- said so, never a
    // bare "tool" that reads as a tool of that name.
    Transcript tail;
    tail.messages = {transcript.messages[1]};
    CHECK(Contains(Render(tail, options).document,
                   "=== Tool ===\n\n✓ (call outside the export) $ ls\n"));
    // A result that names its tool is named by it.
    Transcript named;
    named.messages = {ToolResultWith(1, "b", {{"kind", "process"},
                                              {"tool_name", "bash"},
                                              {"command", "ls"},
                                              {"exit_code", 0}})};
    CHECK(Contains(Render(named, options).document, "=== Tool ===\n\n✓ bash $ ls\n"));
    // A name of control characters alone names nothing.
    Transcript unnamed;
    unnamed.messages = {ToolResultWith(1, "b", {{"kind", "process"},
                                                {"tool_name", "\x1b\x07"},
                                                {"command", "ls"},
                                                {"exit_code", 0}})};
    CHECK(Contains(Render(unnamed, options).document,
                   "=== Tool ===\n\n✓ (call outside the export) $ ls\n"));

    // A compaction start between them: the call is known, just not shown.
    transcript.compactions = {Compaction(1, 0, "folded")};
    options.compaction = 0;
    CHECK(Contains(Render(transcript, options).document, "\n✓ bash $ ls\n"));
}

TEST_CASE("session-export: last reads only the newest messages", "[session_export]") {
    PagedApi api;
    api.whole = Sample();
    api.page_size = 4;   // the server would give more; the read asks for only 3
    const auto transcript = FetchTranscript(api, "abc", 3);
    REQUIRE(transcript.has_value());
    CHECK(api.calls == 1);
    REQUIRE(transcript->messages.size() == 3);
    CHECK(transcript->messages.front().seq() == 3);
    CHECK(transcript->earlier_omitted);

    ExportOptions options;
    options.session_id = "abc";
    options.plain_text = true;
    const Rendered tail = Render(*transcript, options);
    const std::string& doc = tail.document;
    CHECK(tail.messages == 3);
    CHECK(doc.starts_with("Session abc (the last 3 messages; earlier ones not read)\n"));
    CHECK_FALSE(Contains(doc, "first question"));
    CHECK(Contains(doc, "second question"));

    // Asking for more than there is reads it all, and says nothing is missing.
    api.calls = 0;
    const auto whole = FetchTranscript(api, "abc", 50);
    REQUIRE(whole.has_value());
    CHECK(whole->messages.size() == 6);
    CHECK_FALSE(whole->earlier_omitted);
    CHECK(Render(*whole, options).document.starts_with("Session abc\n"));

    // Below 1 reads nothing: the server would take a 0 limit as a full page.
    api.calls = 0;
    const auto none = FetchTranscript(api, "abc", 0);
    REQUIRE(none.has_value());
    CHECK(api.calls == 0);
    CHECK(none->messages.empty());

    // A tail that begins at a tool result, read through the bound: brief
    // mode gives it its own line rather than dropping it.
    const auto cut = FetchTranscript(api, "abc", 1);
    REQUIRE(cut.has_value());
    options.tools = ToolCalls::kBrief;
    CHECK(Contains(Render(*cut, options).document,
                   "=== Tool ===\n\n✓ (call outside the export)"));
    options.tools = ToolCalls::kFull;

    // Through the method: the argument reaches the read.
    ExportMethod method(&api);
    CHECK(Contains(method.Call(R"({"session_id": "abc", "last": 2, "format": "text"})"),
                   "(the last 2 messages"));
}

TEST_CASE("session-export: brief lines survive odd results", "[session_export]") {
    // Wrong-typed fields fall back to the summary instead of throwing.
    const nlohmann::json bad_diff = {{"kind", "diff"}, {"path", "a"}, {"created", 1},
                                     {"hunks", {{{"lines", {{{"op", 7}}, "not an object"}}}}}};
    const nlohmann::json bad_process = {{"kind", "process"}, {"command", "ls"},
                                        {"cancelled", "yes"}, {"exit_code", "0"}};
    Transcript transcript;
    transcript.messages = {Calls(0, {{"d", "edit"}, {"p", "bash"}, {"f", "bash"}}),
                           ToolResultWith(1, "d", bad_diff), ToolResultWith(2, "p", bad_process),
                           ToolResultWith(3, "f", nullptr, /*is_error=*/true)};
    ExportOptions options;
    options.tools = ToolCalls::kBrief;
    options.plain_text = true;
    std::string doc;
    REQUIRE_NOTHROW(doc = Render(transcript, options).document);
    INFO(doc);
    CHECK(Contains(doc, "✓ edit a  +0 -0\n"));   // the lines it could not read, not counted
    CHECK(Contains(doc, "✓ bash $ ls  exit ?\n"));
    CHECK(Contains(doc, "✗ bash the summary\n"));   // failed, no display: the summary

    // A pending call with no input: the name alone.
    Transcript bare;
    v1::StoredMessage call;
    call.mutable_message()->set_role(v1::ROLE_ASSISTANT);
    auto* use = call.mutable_message()->add_content()->mutable_tool_use();
    use->set_id("x");
    use->set_name("wait");
    bare.messages = {call};
    CHECK(Contains(Render(bare, options).document, "\n○ wait\n"));
}

TEST_CASE("session-export: brief mode keeps a subagent's report whole", "[session_export]") {
    Transcript transcript;
    transcript.messages = {Calls(0, {{"s", "spawn_subagent"}}),
                           ToolResultWith(1, "s", nullptr), UserText(2, "next")};
    ExportOptions options;
    options.tools = ToolCalls::kBrief;
    options.plain_text = true;
    const std::string doc = Render(transcript, options).document;
    INFO(doc);
    CHECK(Contains(doc, "✓ spawn_subagent the summary\n"));
    CHECK(Contains(doc, "RESULT BODY"));   // the report, as the chat's system row shows it
}
