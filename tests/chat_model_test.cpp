// The chat view's data plane: message-kind categorization, the command-notice
// routing, and the scrollback cursor. Pure -- the FTXUI rendering on top of
// this is deliberately not unit-tested (ARCHITECTURE.md "Testing").
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <type_traits>

#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/scrollback_refresh.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/ui_policy.hpp"

using namespace minimal;
using minimal::client::ChatRowKind;

namespace {

v1::StoredMessage MakeMessage(v1::Role role, std::vector<v1::ContentBlock> blocks,
                              int64_t seq = 0) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(role);
    for (auto& block : blocks) {
        *stored.mutable_message()->add_content() = std::move(block);
    }
    return stored;
}

v1::ContentBlock TextBlock(std::string text) {
    v1::ContentBlock block;
    block.mutable_text()->set_text(std::move(text));
    return block;
}

v1::ContentBlock ToolUse(const std::string& id, const std::string& name) {
    v1::ContentBlock block;
    block.mutable_tool_use()->set_id(id);
    block.mutable_tool_use()->set_name(name);
    return block;
}

v1::ContentBlock ToolResult(const std::string& id, const std::string& text, bool is_error) {
    v1::ContentBlock block;
    block.mutable_tool_result()->set_tool_use_id(id);
    block.mutable_tool_result()->set_is_error(is_error);
    block.mutable_tool_result()->add_content()->mutable_text()->set_text(text);
    return block;
}

v1::StoredMessage Attributed(v1::StoredMessage stored, const std::string& agent,
                             const std::string& model) {
    stored.set_agent_preset(agent);
    stored.set_model(model);
    return stored;
}

}  // namespace

TEST_CASE("AssistantLabel shows agent (short model) and degrades per missing half",
          "[chat_model][attribution]") {
    CHECK(client::AssistantLabel("build", "anthropic/sonnet-4-5") == "build (sonnet-4-5)");
    CHECK(client::AssistantLabel("build", "openrouter/anthropic/claude-opus-5") ==
          "build (claude-opus-5)");
    CHECK(client::AssistantLabel("build", "") == "build");
    CHECK(client::AssistantLabel("", "openai/gpt-5") == "gpt-5");
    CHECK(client::AssistantLabel("", "") == "assistant");
}

TEST_CASE("assistant rows carry their message's attribution; user rows do not",
          "[chat_model][attribution]") {
    // Descending, as GetMessages returns it.
    const std::vector<v1::StoredMessage> page = {
        Attributed(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("hi")}, 1), "build",
                   "anthropic/sonnet-4-5"),
        MakeMessage(v1::ROLE_USER, {TextBlock("hello")}, 0),
    };
    const auto rows = client::ChatRowsFromMessages(page);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].kind == ChatRowKind::UserText);
    CHECK(rows[0].agent.empty());
    CHECK(rows[1].kind == ChatRowKind::AgentMarkdown);
    CHECK(rows[1].agent == "build");
    CHECK(rows[1].model == "anthropic/sonnet-4-5");
}

TEST_CASE("a switch divider marks where the agent or model changed",
          "[chat_model][attribution]") {
    const std::vector<v1::StoredMessage> page = {
        Attributed(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("c")}, 5), "plan", "openai/gpt-5"),
        MakeMessage(v1::ROLE_USER, {TextBlock("q3")}, 4),
        Attributed(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("b")}, 3), "build",
                   "anthropic/sonnet-4-5"),
        MakeMessage(v1::ROLE_USER, {TextBlock("q2")}, 2),
        Attributed(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("a")}, 1), "build",
                   "anthropic/sonnet-4-5"),
        MakeMessage(v1::ROLE_USER, {TextBlock("q1")}, 0),
    };
    const auto rows = client::ChatRowsFromMessages(page);
    // q1, a, q2, b (same speaker: no divider), q3, [switch], c
    REQUIRE(rows.size() == 7);
    CHECK(rows[3].kind == ChatRowKind::AgentMarkdown);
    CHECK(rows[4].kind == ChatRowKind::UserText);
    REQUIRE(rows[5].kind == ChatRowKind::Switch);
    CHECK(rows[5].switch_from_agent == "build");
    CHECK(rows[5].switch_from_model == "anthropic/sonnet-4-5");
    CHECK(rows[5].agent == "plan");
    CHECK(rows[5].model == "openai/gpt-5");
    CHECK(rows[5].seq == 5);   // the message where the change took effect
    CHECK(rows[6].kind == ChatRowKind::AgentMarkdown);
    CHECK_FALSE(client::CollapsedByDefault(rows[5]));
}

TEST_CASE("unknown attribution never draws a switch divider", "[chat_model][attribution]") {
    // Pre-attribution history followed by labeled rows: that is history
    // getting a label, not a switch.
    const std::vector<v1::StoredMessage> page = {
        Attributed(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("new")}, 3), "build",
                   "anthropic/sonnet-4-5"),
        MakeMessage(v1::ROLE_USER, {TextBlock("q2")}, 2),
        MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("old")}, 1),
        MakeMessage(v1::ROLE_USER, {TextBlock("q1")}, 0),
    };
    const auto rows = client::ChatRowsFromMessages(page);
    REQUIRE(rows.size() == 4);
    for (const auto& row : rows) CHECK(row.kind != ChatRowKind::Switch);
    CHECK(rows[1].agent.empty());   // the old row stays unlabeled
}

TEST_CASE("LabelContinuations labels an assistant turn once, resetting at boundaries",
          "[chat_model][labels]") {
    using client::ChatRow;
    const auto row = [](ChatRowKind kind) { return ChatRow{.kind = kind}; };
    const std::vector<ChatRow> rows = {
        row(ChatRowKind::UserText),        // 0
        row(ChatRowKind::AgentMarkdown),   // 1 labeled
        row(ChatRowKind::ToolActivity),    // 2
        row(ChatRowKind::Thinking),        // 3
        row(ChatRowKind::AgentMarkdown),   // 4 continuation
        row(ChatRowKind::Switch),          // 5 boundary
        row(ChatRowKind::AgentMarkdown),   // 6 labeled again (new speaker)
        row(ChatRowKind::System),          // 7 boundary
        row(ChatRowKind::AgentMarkdown),   // 8 labeled
        row(ChatRowKind::UserText),        // 9
        row(ChatRowKind::AgentMarkdown),   // 10 labeled
    };
    const auto continuations = client::LabelContinuations(rows);
    REQUIRE(continuations.size() == rows.size());
    const std::vector<bool> expected = {false, false, false, false, true, false,
                                        false, false, false, false, false};
    CHECK(continuations == expected);
}

TEST_CASE("SummarizeToolInput is the same generic dump for every tool name",
          "[chat_model][tool_summary]") {
    // A better line is the tool's own business (Tool::Summary -> the wire
    // summary); the client never special-cases a tool by name.
    nlohmann::json input = {{"command", "ls -la"}};
    CHECK(client::SummarizeToolInput(input) == input.dump());
}

TEST_CASE("SummarizeToolInput is empty for null/empty input, not a bare \"{}\"",
          "[chat_model][tool_summary]") {
    CHECK(client::SummarizeToolInput(nlohmann::json::object()).empty());
    CHECK(client::SummarizeToolInput(nlohmann::json()).empty());
}

TEST_CASE("OneLineSummary collapses a multi-line wire summary to one line",
          "[chat_model][tool_summary]") {
    // The live tool row and the tools panel render the summary as ONE
    // text() -- which ftxui sizes as a single row regardless of embedded
    // '\n's, so heredocs and line continuations used to spill over every
    // row below them (frame_renderer.cpp's notice-path bug class).
    // The first line and a count, not the lines joined by spaces: joined, a
    // script read as a different one-line command ("cd src for d in ...").
    const auto summary = client::OneLineSummary("$ cat <<EOF\nhello\nworld\nEOF");
    CHECK(summary == "$ cat <<EOF … +3 lines");
}

TEST_CASE("FirstLineSummary keeps one-liners and counts the lines a script hides",
          "[chat_model][tool_summary]") {
    CHECK(client::FirstLineSummary("make test") == "make test");
    CHECK(client::FirstLineSummary("cd src\nls") == "cd src … +1 line");
    // Blank lines around the script are not lines the reader is missing.
    CHECK(client::FirstLineSummary("\ncd src\r\nls\n\n") == "cd src … +1 line");
    CHECK(client::FirstLineSummary("\n \n").empty());
    // A blank line inside the script is still one the reader is missing.
    CHECK(client::FirstLineSummary("a\n\nb\n\n") == "a … +2 lines");
}

TEST_CASE("a truncated summary keeps its ellipsis inside the cap", "[chat_model][tool_summary]") {
    const std::string line(client::kLiveToolSummaryBytes + 1, 'x');
    CHECK(client::OneLineSummary(line).size() == client::kLiveToolSummaryBytes);
    const nlohmann::json input = {{"command", std::string(500, 'y')}};
    CHECK(client::InputSummary(input).size() <= client::kToolInputSummaryBytes);
}

TEST_CASE("OneLineSummary truncates an overlong command mid-content",
          "[chat_model][tool_summary]") {
    std::string command(500, 'x');
    const auto summary = client::OneLineSummary("$ " + command);
    CHECK(summary.size() < command.size());
    CHECK(summary.size() > 0);
    CHECK(summary.compare(summary.size() - 3, 3, "…") == 0);   // trailing ellipsis
    // Single-line, under-cap summaries pass through byte-for-byte.
    CHECK(client::OneLineSummary("plain") == "plain");
}

TEST_CASE("SelectRowWindow: everything visible elides nothing",
          "[chat_model][row_window]") {
    const std::vector<client::RowSpan> spans = {{0, 4}, {6, 9}, {11, 14}};
    const auto sel = client::SelectRowWindow(spans, /*visible_top=*/0, /*visible_bottom=*/14,
                                             /*margin=*/0, {});
    CHECK(sel.first == 0);
    CHECK(sel.last == 2);
    CHECK_FALSE(sel.rows_elided_above);
    CHECK_FALSE(sel.rows_elided_below);
    CHECK(sel.above_lines == 0);
    CHECK(sel.below_lines == 0);
}

TEST_CASE("SelectRowWindow: the window slides with the visible range and sizes the fillers",
          "[chat_model][row_window]") {
    const std::vector<client::RowSpan> spans = {{0, 4}, {6, 9}, {11, 14}};
    // A viewport exactly on the middle row.
    const auto sel = client::SelectRowWindow(spans, 6, 9, 0, {});
    CHECK(sel.first == 1);
    CHECK(sel.last == 1);
    CHECK(sel.rows_elided_above);
    CHECK(sel.rows_elided_below);
    // Above: row 0's full span [0,4] plus the spacer gap [5,5].
    CHECK(sel.above_lines == 6);
    // Below: row 1's skipped trailing spacer [10], row 2's span [11,14],
    // and row 2's own trailing spacer [15] -- everything up to the live
    // block, which renders for real and is not counted.
    CHECK(sel.below_lines == 6);
}

TEST_CASE("SelectRowWindow: the margin widens the intersection",
          "[chat_model][row_window]") {
    const std::vector<client::RowSpan> spans = {{0, 4}, {6, 9}, {11, 14}};
    // Margin 2 widens [6,9] to [4,11]: row 0's tail (y=4) and row 2's head
    // (y=11) both now touch the range -- the window grows to all three rows.
    const auto sel = client::SelectRowWindow(spans, 6, 9, /*margin=*/2, {});
    CHECK(sel.first == 0);
    CHECK(sel.last == 2);
    CHECK(sel.above_lines == 0);
    CHECK(sel.below_lines == 0);
    // With no margin the same viewport only ever saw the middle row (the
    // sliding test above) -- the margin is what pulled its neighbors in.
}

TEST_CASE("SelectRowWindow: force-includes pull far rows into a contiguous range",
          "[chat_model][row_window]") {
    const std::vector<client::RowSpan> spans = {{0, 4}, {6, 9}, {11, 14}};
    // Pinned at the bottom, but the row cursor targets the FIRST row: the
    // window must span the whole transcript (contiguous), everything
    // force-include between stays rendered.
    const auto sel = client::SelectRowWindow(spans, 11, 14, 0, {0});
    CHECK(sel.first == 0);
    CHECK(sel.last == 2);
    CHECK_FALSE(sel.rows_elided_above);
    CHECK(sel.above_lines == 0);
    // Out-of-range force-includes are dropped, not clamped.
    const auto sel2 = client::SelectRowWindow(spans, 11, 14, 0, {0, 99});
    CHECK(sel2.first == 0);
    CHECK(sel2.last == 2);
}

TEST_CASE("SelectRowWindow: clamps and the empty-viewport fallback",
          "[chat_model][row_window]") {
    const std::vector<client::RowSpan> spans = {{0, 4}, {6, 9}, {11, 14}};
    // A visible range poking above the content top clamps cleanly.
    const auto sel = client::SelectRowWindow(spans, -10, 2, 0, {});
    CHECK(sel.first == 0);
    CHECK(sel.last == 0);
    CHECK(sel.below_lines == 11);
    // A viewport entirely inside a spacer gap renders the newest row rather
    // than nothing.
    const auto gap = client::SelectRowWindow(spans, 10, 10, 0, {});
    CHECK(gap.first == 2);
    CHECK(gap.last == 2);
}

TEST_CASE("a plain conversation renders user text and agent markdown",
          "[chat_model]") {
    // Descending seq, as GetMessages returns: assistant LAST (seq 1), user
    // FIRST (seq 0). Display order is the reverse.
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("**hello**")}));
    page.push_back(MakeMessage(v1::ROLE_USER, {TextBlock("hi there")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 2);
    CHECK(rows[0].kind == ChatRowKind::UserText);
    // Verbatim, the markdown left alone: a user's typed underscores are not
    // emphasis. The VIEW chooses the styling; the row only records the kind.
    CHECK(rows[0].text == "hi there");
    CHECK(rows[1].kind == ChatRowKind::AgentMarkdown);
    CHECK(rows[1].text == "**hello**");
}

TEST_CASE("@-mention attachment blocks become attachment rows, text stays verbatim",
          "[chat_model][mention]") {
    // The E3 expansion shape: verbatim block 0, framed blocks after.
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(
        v1::ROLE_USER,
        {TextBlock("see @a.md"), TextBlock("<file path=\"a.md\">\nA\n</file>"),
         TextBlock("<file-tree path=\"src/\">\nmain.cpp\n</file-tree>")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 3);
    CHECK(rows[0].kind == ChatRowKind::UserText);
    CHECK(rows[1].kind == ChatRowKind::UserAttachment);
    CHECK(rows[1].attachment_path == "a.md");
    CHECK(rows[2].kind == ChatRowKind::UserAttachment);
    CHECK(rows[2].attachment_path == "src/");
}

TEST_CASE("a tool call whose result is in the page renders ONCE, with name and body",
          "[chat_model]") {
    // Descending: the RESULT is newer than its use (the use ran first), so it
    // comes first in the page. The use used to push a SECOND, empty row --
    // the "tool bash" with nothing under it, once per call.
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_USER, {ToolResult("t1", "stdout tail", false)}));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "bash")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 1);
    // The result row is the authoritative rendering: the call's name (which
    // rides on the USE) joined with the output body.
    CHECK(rows[0].kind == ChatRowKind::ToolActivity);
    CHECK(rows[0].tool_name == "bash");
    CHECK(rows[0].text == "stdout tail");
    CHECK_FALSE(rows[0].tool_is_error);
    CHECK_FALSE(rows[0].tool_pending);
}

TEST_CASE("a tool_use with no result in the page stays, flagged pending",
          "[chat_model]") {
    // An in-flight call (or a window boundary that cut between the pair):
    // dropping the row entirely would hide a call the model made, so it
    // renders as pending instead.
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "bash")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 1);
    CHECK(rows[0].kind == ChatRowKind::ToolActivity);
    CHECK(rows[0].tool_name == "bash");
    CHECK(rows[0].text.empty());
    CHECK(rows[0].tool_pending);
}

TEST_CASE("a tool result's display_json becomes the row's tool_display; malformed is dropped",
          "[chat_model][display]") {
    auto result = ToolResult("t1", "replaced 1 occurrence", false);
    result.mutable_tool_result()->set_display_json(R"({"kind":"diff","path":"a.cpp","hunks":[]})");
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_USER, {result}));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "edit")}));

    auto rows = client::ChatRowsFromMessages(page);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].tool_display.at("kind") == "diff");
    CHECK(rows[0].tool_display.at("path") == "a.cpp");
    // A diff is the review surface for a change: it starts expanded, unlike
    // other tool rows.
    CHECK_FALSE(client::CollapsedByDefault(rows[0]));

    page[0].mutable_message()->mutable_content(0)->mutable_tool_result()->set_display_json(
        "{not json");
    rows = client::ChatRowsFromMessages(page);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].tool_display.is_null());
    CHECK(rows[0].text == "replaced 1 occurrence");   // the row itself survives
    CHECK(client::CollapsedByDefault(rows[0]));
}

TEST_CASE("an errored tool result is marked, not hidden", "[chat_model]") {
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_USER, {ToolResult("t1", "boom", true)}));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "bash")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 1);
    CHECK(rows[0].tool_is_error);
}

TEST_CASE("no tool's result is special-cased by its name", "[chat_model]") {
    // The client names no plugin's tool: a child's answer, returned as its
    // spawn call's result, renders like any tool's result.
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_USER, {ToolResult("t1", "child text", false)}));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "spawn_subagent")}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 1);
    CHECK(rows[0].kind == ChatRowKind::ToolActivity);
    CHECK(rows[0].tool_name == "spawn_subagent");
    CHECK(rows[0].text == "child text");
}

TEST_CASE("thinking blocks become thinking rows", "[chat_model]") {
    std::vector<v1::StoredMessage> page;
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT,
                               {[] {
                                    v1::ContentBlock b;
                                    b.mutable_thinking()->set_text("pondering");
                                    return b;
                                }()}));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 1);
    CHECK(rows[0].kind == ChatRowKind::Thinking);
    CHECK(rows[0].text == "pondering");
}

TEST_CASE("an empty page yields no rows", "[chat_model]") {
    CHECK(client::ChatRowsFromMessages({}).empty());
}

// Regression: every branch of the per-message dispatch used to `continue`
// past the seq-stamping loop at the bottom, so only the plain-text-user
// branch (the sole case with no early exit) ever stamped its rows -- every
// assistant, tool-result and harness-injection row kept the -1 "synthetic"
// sentinel. ChatView's render cache is keyed on (seq, occurrence-within-seq)
// (view/chat_view.cpp), so those rows all collapsed into one bucket keyed by
// POSITION instead of by message identity: paging in an older page shifts
// every position, and the cache then serves a stale render under the wrong
// message. One page exercising every branch: assistant text and two tool
// uses with their results.
TEST_CASE("every row carries its source message's seq, whatever branch produced it",
          "[chat_model][regression]") {
    std::vector<v1::StoredMessage> page;
    // Descending by seq, as GetMessages returns.
    page.push_back(MakeMessage(v1::ROLE_USER, {ToolResult("spawn1", "child text", false)},
                               /*seq=*/40));
    page.push_back(
        MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("spawn1", "spawn_subagent")}, /*seq=*/30));
    page.push_back(MakeMessage(v1::ROLE_USER, {ToolResult("t1", "stdout tail", false)},
                               /*seq=*/20));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "bash")}, /*seq=*/10));
    page.push_back(MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("hello")}, /*seq=*/0));

    const auto rows = client::ChatRowsFromMessages(page);

    REQUIRE(rows.size() == 3);
    // Display order (oldest first): text(0), bash result(20) -- the use's row
    // is deduped into it -- then the spawn's result(40), deduped the same way.
    CHECK(rows[0].kind == ChatRowKind::AgentMarkdown);
    CHECK(rows[0].seq == 0);
    CHECK(rows[1].kind == ChatRowKind::ToolActivity);
    CHECK(rows[1].seq == 20);
    CHECK(rows[1].tool_name == "bash");
    CHECK(rows[2].kind == ChatRowKind::ToolActivity);
    CHECK(rows[2].seq == 40);
    for (const auto& row : rows) CHECK(row.seq >= 0);   // none left at the -1 sentinel
}

// --- command results: never chat -------------------------------------------

TEST_CASE("a command result becomes a notice with the right error flag",
          "[chat_model][command]") {
    v1::CommandResult ok;
    ok.set_status(v1::COMMAND_STATUS_OK);
    ok.set_message("agent: build");
    const auto ok_notice = client::NoticeFromCommandResult(ok);
    CHECK_FALSE(ok_notice.is_error);
    CHECK(ok_notice.message == "agent: build");

    v1::CommandResult bad;
    bad.set_status(v1::COMMAND_STATUS_ERROR);
    bad.set_message("usage: /agent <name>");
    CHECK(client::NoticeFromCommandResult(bad).is_error);
}

// The §4.4 invariant, expressed in the type system rather than by a check:
// a CommandNotice has NO conversion to the chat model's row type, so no future
// edit can "render a command result as a chat row" without defeating an
// explicit static_assert. Proven load-bearing by construction: adding such a
// conversion fails this compilation, which is the test.
static_assert(!std::is_convertible_v<client::CommandNotice, client::ChatRow>);
static_assert(!std::is_constructible_v<client::ChatRow, client::CommandNotice>);

// --- scrollback cursor ------------------------------------------------------

TEST_CASE("nothing loaded yet: fetch the newest page, cursorless", "[chat_model][scrollback]") {
    CHECK_FALSE(client::NextScrollbackCursor(-1, /*has_earlier=*/true).has_value());
}

TEST_CASE("history remains: the cursor is the oldest seq loaded", "[chat_model][scrollback]") {
    const auto cursor = client::NextScrollbackCursor(41, /*has_earlier=*/true);
    REQUIRE(cursor.has_value());
    CHECK(*cursor == 41);
}

TEST_CASE("history exhausted: no next page", "[chat_model][scrollback]") {
    CHECK_FALSE(client::NextScrollbackCursor(41, /*has_earlier=*/false).has_value());
}

// --- newest-slice refresh decision (AdvanceScrollbackRefresh) ----------------

namespace {

using client::ScrollbackRefreshAction;
using client::ScrollbackRefreshState;
using Snapshot = client::SessionState::Snapshot;

Snapshot SnapAt(uint64_t generation, uint64_t refresh_seq) {
    Snapshot snap;
    snap.fetch_generation = generation;
    snap.refresh_seq = refresh_seq;
    snap.refresh_succeeded = true;
    return snap;
}

}  // namespace

TEST_CASE("a fresh tab fetches the newest slice on its first frame",
          "[chat_model][refresh]") {
    ScrollbackRefreshState state;   // fetched_generation: nullopt
    const auto snap = SnapAt(0, 0);
    CHECK(AdvanceScrollbackRefresh(state, snap) == ScrollbackRefreshAction::kSubmit);
    CHECK(state.refresh_pending);
    CHECK(state.refresh_seq_seen == 0);
    CHECK(state.refresh_from_generation == 0);
}

TEST_CASE("an in-flight refresh is not resubmitted", "[chat_model][refresh]") {
    ScrollbackRefreshState state;
    (void)AdvanceScrollbackRefresh(state, SnapAt(0, 0));
    // Same frame later (refresh_seq unmoved): nothing to do.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(0, 0)) == ScrollbackRefreshAction::kNone);
    CHECK(state.refresh_pending);
}

TEST_CASE("a resolved SUCCESSFUL empty page marks current instead of retrying forever",
          "[chat_model][refresh]") {
    // THE 20 Hz LOOP: a fresh tab's initial fetch resolves with no rows (the
    // transcript is empty), moving no version. Marking current on success --
    // not only on a version change -- is what stops the every-frame
    // GetMessages retry.
    ScrollbackRefreshState state;
    (void)AdvanceScrollbackRefresh(state, SnapAt(0, 0));
    // No new content, but the request resolved successfully.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(0, 1)) == ScrollbackRefreshAction::kNone);
    CHECK_FALSE(state.refresh_pending);
    REQUIRE(state.fetched_generation.has_value());
    CHECK(*state.fetched_generation == 0);
    // And a settled tab stays settled.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(0, 1)) == ScrollbackRefreshAction::kNone);
}

TEST_CASE("a resolved FAILED fetch leaves the mismatch so the same frame retries",
          "[chat_model][refresh]") {
    ScrollbackRefreshState state;
    (void)AdvanceScrollbackRefresh(state, SnapAt(0, 0));
    auto failed = SnapAt(0, 1);
    failed.refresh_succeeded = false;
    CHECK(AdvanceScrollbackRefresh(state, failed) == ScrollbackRefreshAction::kSubmit);
    CHECK(state.refresh_pending);   // resubmitted immediately
    CHECK(!state.fetched_generation.has_value());
}

TEST_CASE("a turn-end version bump fetches even though streaming text is still held",
          "[chat_model][refresh]") {
    // THE MISSING-PROMPT BUG: the accumulated streaming text is cleared only
    // BY the applying refresh, so gating the turn-end fetch on "text empty"
    // consumed the version bump with a latch and no fetch ever fired. The
    // turn boundary -- Snapshot::turn_ended -- is what unlocks it.
    ScrollbackRefreshState state;
    state.fetched_generation = 4;
    auto snap = SnapAt(5, 0);
    snap.has_streaming_text = true;
    snap.turn_ended = true;
    CHECK(AdvanceScrollbackRefresh(state, snap) == ScrollbackRefreshAction::kSubmit);
    CHECK(state.refresh_from_generation == 5);
}

TEST_CASE("a version bump mid-turn with live streaming text fetches anyway",
          "[chat_model][refresh]") {
    // A tool round finishing bumps the version WHILE the turn keeps
    // streaming, and the fetch is safe mid-turn by construction:
    // ApplyScrollbackPage's content-matched retirement swaps in exactly the
    // persisted rows that cover the finished rounds' live segments, leaving
    // anything still open or running live. (The old latch -- "the streaming
    // block IS the content until the turn ends" -- was what made live tool
    // rows structurally different from their persisted twins.)
    ScrollbackRefreshState state;
    state.fetched_generation = 4;
    auto snap = SnapAt(5, 0);
    snap.has_streaming_text = true;
    snap.turn_ended = false;
    CHECK(AdvanceScrollbackRefresh(state, snap) == ScrollbackRefreshAction::kSubmit);
    CHECK(state.refresh_pending);
    CHECK(state.refresh_from_generation == 5);
}

TEST_CASE("empty streaming text fetches regardless of the turn flag",
          "[chat_model][refresh]") {
    // The idle path (resync also clears the accumulation mid-turn): nothing
    // live on screen, a version mismatch must reach a fetch.
    ScrollbackRefreshState state;
    state.fetched_generation = 4;
    auto snap = SnapAt(5, 0);
    snap.turn_ended = false;
    CHECK(AdvanceScrollbackRefresh(state, snap) == ScrollbackRefreshAction::kSubmit);
}

TEST_CASE("a successful refresh marks the generation it was submitted at",
          "[chat_model][refresh]") {
    ScrollbackRefreshState state;
    (void)AdvanceScrollbackRefresh(state, SnapAt(4, 0));
    // The worker applied a page (a page apply moves transcript_version, not
    // fetch_generation) and resolved: settled.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(4, 1)) == ScrollbackRefreshAction::kNone);
    REQUIRE(state.fetched_generation.has_value());
    CHECK(*state.fetched_generation == 4);
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(4, 1)) == ScrollbackRefreshAction::kNone);
}

TEST_CASE("a trigger that lands while a fetch is in flight earns its own fetch",
          "[chat_model][refresh]") {
    // THE VANISHING TOOL ROWS: a tool round finishing starts a mid-turn fetch
    // (generation 4); the turn completes while it is in flight (generation
    // 5, the final round's rows now persisted). The in-flight fetch resolves
    // having seen only what existed at 4 -- marking 5 handled skipped the
    // turn-end fetch, and the final round's tool rows never arrived.
    ScrollbackRefreshState state;
    state.fetched_generation = 3;
    REQUIRE(AdvanceScrollbackRefresh(state, SnapAt(4, 0)) == ScrollbackRefreshAction::kSubmit);
    // Still in flight when the turn ends: nothing new is submitted yet.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(5, 0)) == ScrollbackRefreshAction::kNone);
    // The fetch resolves: generation 4 is covered, 5 is not -- refetch now.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(5, 1)) == ScrollbackRefreshAction::kSubmit);
    CHECK(*state.fetched_generation == 4);
    CHECK(state.refresh_from_generation == 5);
    // And that one settles the tab.
    CHECK(AdvanceScrollbackRefresh(state, SnapAt(5, 2)) == ScrollbackRefreshAction::kNone);
    CHECK(*state.fetched_generation == 5);
}

TEST_CASE("row slots name content, not position: a result arriving shifts no key",
          "[chat_model][regression]") {
    // The chat view keys its render cache and row geometry on (seq, slot).
    // The old key -- occurrence within the seq -- shifted when the pending
    // tool_use row dropped out once its result arrived, and the cache then
    // served one row's render under another row's key.
    const auto assistant =
        MakeMessage(v1::ROLE_ASSISTANT, {ToolUse("t1", "bash"), TextBlock("after the call")}, 1);
    const std::vector<v1::StoredMessage> before = {assistant,
                                                   MakeMessage(v1::ROLE_USER, {TextBlock("go")}, 0)};
    const auto pending = client::ChatRowsFromMessages(before);
    REQUIRE(pending.size() == 3);
    CHECK(pending[1].tool_pending);
    CHECK(pending[1].slot == 0);
    CHECK(pending[2].kind == ChatRowKind::AgentMarkdown);
    CHECK(pending[2].slot == 1);

    const std::vector<v1::StoredMessage> after = {
        MakeMessage(v1::ROLE_USER, {ToolResult("t1", "ok", false)}, 2), assistant,
        MakeMessage(v1::ROLE_USER, {TextBlock("go")}, 0)};
    const auto settled = client::ChatRowsFromMessages(after);
    REQUIRE(settled.size() == 3);
    CHECK(settled[1].kind == ChatRowKind::AgentMarkdown);
    CHECK(settled[1].seq == 1);
    CHECK(settled[1].slot == 1);   // same key as before the result arrived
    CHECK(settled[2].seq == 2);
    CHECK(settled[2].slot == 0);
}

TEST_CASE("compactions interleave right after the message they ran at", "[chat_model][compaction]") {
    // Descending, as GetMessages returns it.
    const std::vector<v1::StoredMessage> page = {
        MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("second answer")}, 3),
        MakeMessage(v1::ROLE_USER, {TextBlock("second question")}, 2),
        MakeMessage(v1::ROLE_ASSISTANT, {TextBlock("first answer")}, 1),
        MakeMessage(v1::ROLE_USER, {TextBlock("first question")}, 0),
    };
    v1::CompactionEvent compaction;
    compaction.set_at_seq(1);
    compaction.set_boundary_seq(0);
    compaction.set_folded_messages(1);
    compaction.set_tokens_before(712'000);
    compaction.set_tokens_after(168'000);
    compaction.set_summary("## Current task\nthe task");
    compaction.set_trigger("auto");
    v1::CompactionEvent elsewhere;   // ran at a seq this page does not hold
    elsewhere.set_at_seq(40);
    const std::vector<v1::CompactionEvent> compactions = {compaction, elsewhere};

    const auto rows = client::ChatRowsFromMessages(page, &compactions);
    REQUIRE(rows.size() == 5);
    CHECK(rows[1].kind == ChatRowKind::AgentMarkdown);
    CHECK(rows[2].kind == ChatRowKind::Compaction);
    CHECK(rows[2].seq == 1);
    CHECK(rows[2].text == "## Current task\nthe task");
    CHECK(rows[3].kind == ChatRowKind::UserText);
    CHECK(client::CollapsedByDefault(rows[2]));
    CHECK(client::CompactionHeadline(rows[2]) ==
          "context compacted (auto): 1 message summarized, ~712k -> ~168k tokens (estimated)");

    // Without compactions, the same page is untouched.
    CHECK(client::ChatRowsFromMessages(page).size() == 4);
}

TEST_CASE("a skipped compaction renders as a notice with its warning", "[chat_model][compaction]") {
    const std::vector<v1::StoredMessage> page = {MakeMessage(v1::ROLE_USER, {TextBlock("q")}, 0)};
    v1::CompactionEvent notice;
    notice.set_at_seq(0);
    notice.set_trigger("auto");
    notice.set_skipped(true);
    notice.set_warning("auto-compaction stopped: ...");
    const std::vector<v1::CompactionEvent> compactions = {notice};

    const auto rows = client::ChatRowsFromMessages(page, &compactions);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].compaction_skipped);
    CHECK(rows[1].compaction_warning == "auto-compaction stopped: ...");
    CHECK(client::CompactionHeadline(rows[1]) == "compaction skipped (auto)");
}

TEST_CASE("a compaction row marks its figures as estimates beside the reported size",
          "[chat_model][compaction]") {
    // The status bar shows the backend's count; the row's before/after are
    // bytes/4. The row says which is which, and gives the before-figure in
    // the bar's basis so the two line up.
    const std::vector<v1::StoredMessage> page = {MakeMessage(v1::ROLE_USER, {TextBlock("q")}, 0)};
    v1::CompactionEvent compaction;
    compaction.set_at_seq(0);
    compaction.set_folded_messages(12);
    compaction.set_tokens_before(118'000);
    compaction.set_tokens_after(40'000);
    compaction.set_reported_tokens_before(110'000);
    compaction.set_trigger("auto");
    const std::vector<v1::CompactionEvent> compactions = {compaction};

    const auto rows = client::ChatRowsFromMessages(page, &compactions);
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].compaction_reported_tokens_before == 110'000);
    CHECK(client::CompactionHeadline(rows[1]) ==
          "context compacted (auto): 12 messages summarized, ~118k -> ~40k tokens "
          "(estimated; last reported 110k)");

    CHECK(client::CompactionTokenFigures(0, 0, 5000).empty());
    // One side uncounted: no sizes, rather than "~0".
    CHECK(client::CompactionTokenFigures(120'000, 0, 5000).empty());
    CHECK(client::CompactionTokenFigures(2000, 1000, 0) == "~2k -> ~1k tokens (estimated)");
}

TEST_CASE("ChatRowsFromMessages: text the server wrote into the user role is a harness row",
          "[chat_model]") {
    // A task's result (a background command's, a subagent's) arrives as a
    // tagged user-role message the model must see; it is never the person's
    // text, so it renders as a System row with its frame stripped.
    std::vector<v1::StoredMessage> descending = {
        MakeMessage(v1::ROLE_USER,
                    {TextBlock("<task-result tool_use_id=\"t1\" status=\"ok\">\nthe answer\n"
                               "</task-result>")},
                    2),
        MakeMessage(v1::ROLE_USER, {TextBlock("hello")}, 1),
    };
    const auto rows = client::ChatRowsFromMessages(descending);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].kind == ChatRowKind::UserText);
    CHECK(rows[0].text == "hello");
    CHECK(rows[1].kind == ChatRowKind::System);
    CHECK(rows[1].text == "the answer");
}

TEST_CASE("ChatRowsFromMessages: a delivered signal is its own row, a malformed one stays the "
          "person's",
          "[chat_model][signal]") {
    std::vector<v1::StoredMessage> descending = {
        MakeMessage(v1::ROLE_USER, {TextBlock("<signal source=\"x\">\nunclosed")}, 2),
        MakeMessage(v1::ROLE_USER,
                    {TextBlock("<signal source=\"scheduler\" signal=\"prompt\" "
                               "schedule=\"sch-2\">\nrun &lt;the> tests\n</signal>")},
                    1),
    };
    const auto rows = client::ChatRowsFromMessages(descending);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].kind == ChatRowKind::Signal);
    CHECK(rows[0].seq == 1);
    CHECK(rows[0].text == "run <the> tests");   // the body, unescaped
    CHECK(rows[0].signal.source == "scheduler");
    CHECK(rows[0].signal.signal == "prompt");
    CHECK(rows[0].signal.body.empty());         // it rides `text`, once
    CHECK(rows[1].kind == ChatRowKind::UserText);
    CHECK(rows[1].text == "<signal source=\"x\">\nunclosed");
}

TEST_CASE("a signal row's header: what arrived, then its attributes", "[chat_model][signal]") {
    const minimal::common::SignalFrame prompt{
        .source = "scheduler",
        .signal = "prompt",
        .attributes = {{"due", "2026-12-31 14:05"}, {"schedule", "sch-2"}}};
    CHECK(client::SignalTitle(prompt) == "scheduler · prompt");
    CHECK(client::SignalDetails(prompt) == "due 2026-12-31 14:05 · schedule sch-2");
    CHECK(client::SignalHeadline(prompt) == "scheduler · prompt · due 2026-12-31 14:05 · schedule sch-2");
    // A session message has no signal name; a bare frame no attributes.
    const minimal::common::SignalFrame message{.source = "sessions", .attributes = {{"from", "S1"}}};
    CHECK(client::SignalTitle(message) == "sessions");
    CHECK(client::SignalHeadline(message) == "sessions · from S1");
    const minimal::common::SignalFrame bare{.source = "ci", .signal = "build"};
    CHECK(client::SignalDetails(bare).empty());
    CHECK(client::SignalHeadline(bare) == "ci · build");
}

TEST_CASE("a signal row is a boundary, shown open, and named", "[chat_model][signal]") {
    using client::ChatRow;
    CHECK(client::ToString(ChatRowKind::Signal) == "signal");
    // Nobody at this prompt typed it, and the assistant did not write it:
    // the reply after it is labelled again, as after a notice.
    const std::vector<ChatRow> rows = {
        ChatRow{.kind = ChatRowKind::AgentMarkdown},   // labeled
        ChatRow{.kind = ChatRowKind::Signal},          // boundary
        ChatRow{.kind = ChatRowKind::AgentMarkdown},   // labeled again
    };
    CHECK(client::LabelContinuations(rows) == std::vector<bool>{false, false, false});
    // Its body is why it is there: never folded away, however long.
    CHECK_FALSE(client::CollapsedByDefault(
        ChatRow{.kind = ChatRowKind::Signal, .text = std::string(4096, 'x')}));
}
