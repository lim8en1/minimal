// The list widget's model (sdk/list_model.hpp): paging by cursor, filters,
// lazy children and folding, the virtualization window, the remembered
// state per scope, refetch on a source change, and fetches on a worker.
// No FTXUI: the kit's look and keys are list_view_test.cpp's.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/policy.hpp"

using minimal::client::DefaultFilterState;
using minimal::client::ListFilter;
using minimal::client::ListFilterKind;
using minimal::client::ListFilterState;
using minimal::client::ListModel;
using minimal::client::ListPage;
using minimal::client::ListPageRequest;
using minimal::client::ListRow;
using minimal::client::PageLocally;

namespace {

using Kind = ListModel::Line::Kind;

ListRow Row(std::string id, bool children = false, bool selectable = true) {
    ListRow row;
    row.id = std::move(id);
    row.has_children = children;
    row.selectable = selectable;
    return row;
}

// A server-shaped source: `parent -> rows`, paged by an opaque cursor, the
// filter's "kind" toggle and text applied before the page is cut. Records
// every request.
class FakeSource final : public minimal::client::ListDataSource {
public:
    std::map<std::string, std::vector<ListRow>> tree;
    std::vector<ListPageRequest> requests;
    std::uint64_t generation = 0;
    std::string fail_parent = "-";   // a parent whose fetch fails

    std::optional<ListPage> Fetch(const ListPageRequest& request, std::string& error) override {
        requests.push_back(request);
        if (request.parent_id == fail_parent) {
            error = "boom";
            return std::nullopt;
        }
        std::vector<ListRow> rows;
        for (const auto& row : tree[request.parent_id]) {
            if (!request.filter.IsOn(row.id.substr(0, 1))) continue;   // a toggle per first letter
            if (!request.filter.text.empty() && row.id.find(request.filter.text) == std::string::npos) {
                continue;
            }
            rows.push_back(row);
        }
        // An opaque cursor: "@<index>".
        const std::string cursor = request.cursor.empty() ? "@0" : request.cursor;
        return Wrap(PageLocally(std::move(rows), cursor.substr(1), request.limit));
    }
    std::uint64_t Generation() const override { return generation; }

    std::vector<ListPageRequest> Take() { return std::exchange(requests, {}); }

private:
    static ListPage Wrap(ListPage page) {
        if (!page.next_cursor.empty()) page.next_cursor = "@" + page.next_cursor;
        return page;
    }
};

std::vector<ListRow> Numbered(const std::string& prefix, int count, bool children = false) {
    std::vector<ListRow> rows;
    for (int i = 0; i < count; ++i) rows.push_back(Row(prefix + std::to_string(i), children));
    return rows;
}

std::vector<std::string> Ids(const ListModel& model) {
    std::vector<std::string> ids;
    for (const auto& line : model.Lines()) {
        switch (line.kind) {
            case Kind::Row:
                ids.push_back(std::string(static_cast<std::size_t>(line.depth) * 2, ' ') + line.row.id);
                break;
            case Kind::More:
                ids.push_back("<more>");
                break;
            case Kind::Loading:
                ids.push_back("<loading>");
                break;
            case Kind::Error:
                ids.push_back("<error " + line.error + ">");
                break;
        }
    }
    return ids;
}

ListModel::Options Paged(int page_size, std::vector<ListFilter> filters = {}) {
    ListModel::Options options;
    options.page_size = page_size;
    options.filters = std::move(filters);
    return options;
}

std::vector<ListFilter> KindToggles() {
    ListFilter kinds;
    kinds.kind = ListFilterKind::Toggles;
    kinds.id = "kind";
    kinds.toggles = {{"a", "a rows", "x.a"}, {"b", "b rows", "x.b", /*on_by_default=*/false}};
    ListFilter scope;
    scope.kind = ListFilterKind::Choice;
    scope.id = "scope";
    scope.choices = {{"one", "one"}, {"two", "two"}, {"three", "three"}};
    return {kinds, scope};
}

}  // namespace

TEST_CASE("list: filter defaults and PageLocally's cursor", "[list_model]") {
    const auto state = DefaultFilterState(KindToggles());
    CHECK(state.IsOn("a"));
    CHECK_FALSE(state.IsOn("b"));
    CHECK(state.IsOn("unnamed"));   // a toggle the state does not name is on
    CHECK(state.ChoiceOf("scope") == "one");
    CHECK(state.ChoiceOf("nothing").empty());

    auto page = PageLocally(Numbered("r", 5), "", 2);
    REQUIRE(page.rows.size() == 2);
    CHECK(page.rows[0].id == "r0");
    CHECK(page.next_cursor == "2");
    page = PageLocally(Numbered("r", 5), "4", 2);
    REQUIRE(page.rows.size() == 1);
    CHECK(page.rows[0].id == "r4");
    CHECK(page.next_cursor.empty());   // the last page says so
    CHECK(PageLocally(Numbered("r", 5), "garbage", 2).rows.empty());
    CHECK(PageLocally(Numbered("r", 3), "", 0).rows.size() == 3);   // no limit: all
}

TEST_CASE("list: pages follow the cursor, fetched as the window reaches them", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = Numbered("a", 7);
    ListModel model(source, Paged(3));

    // Nothing is fetched before the first frame.
    CHECK(source->requests.empty());
    CHECK_FALSE(model.Loaded());
    model.Pump();
    CHECK(model.Loaded());
    auto requests = source->Take();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].cursor.empty());
    CHECK(requests[0].limit == 3);
    CHECK(Ids(model) == std::vector<std::string>{"a0", "a1", "a2", "<more>"});
    CHECK(model.SelectedRow()->id == "a0");

    // A window that does not reach "more" fetches nothing.
    auto window = model.Viewport(2);
    CHECK(window.first == 0);
    CHECK(window.count == 2);
    CHECK(source->requests.empty());

    // One that does asks for the next page with the last page's cursor;
    // the source answering at once, the window is laid out again.
    window = model.Viewport(4);
    requests = source->Take();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].cursor == "@3");
    CHECK(Ids(model) ==
          std::vector<std::string>{"a0", "a1", "a2", "a3", "a4", "a5", "<more>"});
    CHECK(window.count == 4);
    // The cursor stepping past the last loaded row fetches the next page
    // and goes on into it, whatever the window.
    model.Move(5);
    CHECK(model.SelectedRow()->id == "a5");
    model.Move(1);
    requests = source->Take();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].cursor == "@6");
    CHECK(model.SelectedRow()->id == "a6");
    CHECK(Ids(model) ==
          std::vector<std::string>{"a0", "a1", "a2", "a3", "a4", "a5", "a6"});
    model.Move(1);   // the last page: nothing more to ask for
    CHECK(source->requests.empty());
}

TEST_CASE("list: the window keeps the cursor in view and moves no further", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = Numbered("a", 20);
    ListModel model(source, Paged(50));
    model.Pump();

    CHECK(model.Viewport(5).first == 0);
    model.Move(4);
    CHECK(model.Viewport(5).first == 0);   // still in view: no scroll
    model.Move(1);
    CHECK(model.Viewport(5).first == 1);   // one past the bottom: one row
    model.Page(1);                          // a page is the window less one row
    CHECK(model.SelectedRow()->id == "a9");
    CHECK(model.Viewport(5).first == 5);
    model.MoveToFirst();
    CHECK(model.Viewport(5).first == 0);
    model.MoveToLast();
    auto window = model.Viewport(5);
    CHECK(window.first == 15);
    CHECK(window.count == 5);
    // A taller window than the list: everything, from the top.
    window = model.Viewport(50);
    CHECK(window.first == 0);
    CHECK(window.count == 20);
    // Moving past either end stays on the end.
    model.Move(100);
    CHECK(model.SelectedRow()->id == "a19");
    model.Move(-100);
    CHECK(model.SelectedRow()->id == "a0");
}

TEST_CASE("list: the cursor skips rows that are not selectable", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a-note", false, false), Row("a1"), Row("a-gap", false, false), Row("a3")};
    ListModel model(source, Paged(50));
    model.Pump();
    CHECK(model.SelectedRow()->id == "a1");   // the first selectable row
    model.Move(1);
    CHECK(model.SelectedRow()->id == "a3");
    model.Move(-1);
    CHECK(model.SelectedRow()->id == "a1");
    CHECK_FALSE(model.SelectLine(0));          // a note takes no click
    CHECK(model.SelectedRow()->id == "a1");
}

TEST_CASE("list: a filter change refetches from the first page; older pages are dropped",
          "[list_model]") {
    // Fetches on a worker the test drives: a page answered for a filter
    // state that has since changed must never show.
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1"), Row("b1"), Row("a2"), Row("b2")};
    std::deque<std::function<void()>> queue;
    int redraws = 0;
    auto options = Paged(50, KindToggles());
    options.post = [&queue](std::function<void()> job) { queue.push_back(std::move(job)); };
    options.redraw = [&redraws] { ++redraws; };
    ListModel model(source, std::move(options));

    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"<loading>"});
    CHECK(model.Loading());
    REQUIRE(queue.size() == 1);
    // Before it runs, the filter changes: a second fetch is queued.
    model.SetToggle("b", true);
    REQUIRE(queue.size() == 2);
    // The first (for the old filter) lands alone: dropped, still loading.
    queue.front()();
    queue.pop_front();
    CHECK(redraws == 1);
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"<loading>"});
    // The second lands: applied.
    queue.front()();
    queue.pop_front();
    CHECK(redraws == 2);
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a1", "b1", "a2", "b2"});
    auto requests = source->Take();
    REQUIRE(requests.size() == 2);
    CHECK_FALSE(requests[0].filter.IsOn("b"));
    CHECK(requests[1].filter.IsOn("b"));

    // Text and a drop-down refetch the same way, the first page again.
    model.SetText("2");
    queue.front()();
    queue.pop_front();
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a2", "b2"});
    model.StepChoice("scope", 1);
    CHECK(model.Filter().ChoiceOf("scope") == "two");
    model.StepChoice("scope", -1);
    model.StepChoice("scope", -1);   // wraps
    CHECK(model.Filter().ChoiceOf("scope") == "three");
    // An unchanged setting fetches nothing.
    const auto queued = queue.size();
    model.SetText("2");
    model.SetChoice("scope", "three");
    CHECK(queue.size() == queued);
}

TEST_CASE("list: the cursor stays on its row across a refetch, and returns when it reappears",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1"), Row("a2"), Row("a3")};
    ListModel model(source, Paged(50, KindToggles()));
    model.Pump();
    model.Move(2);
    REQUIRE(model.SelectedRow()->id == "a3");

    // The source changed (a push): what is shown is fetched again, and the
    // cursor keeps its row though the row moved.
    source->tree[""] = {Row("a0"), Row("a1"), Row("a2"), Row("a3")};
    ++source->generation;
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a0", "a1", "a2", "a3"});
    CHECK(model.SelectedRow()->id == "a3");

    // Filtered out: the cursor lands nearby, its row remembered...
    model.SetText("1");
    model.Pump();
    CHECK(model.SelectedRow()->id == "a1");
    // ...and taken back when the filter lets it in again.
    model.SetText("");
    model.Pump();
    CHECK(model.SelectedRow()->id == "a3");
}

TEST_CASE("list: a remembered row outlives the pages that land before it", "[list_model]") {
    // Re-anchored on the stand-in at the next Rebuild: SelectId of a row not
    // loaded yet, and a filtered-out row, were both lost to a page landing.
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1"), Row("a2"), Row("a3")};
    ListModel model(source, Paged(50, KindToggles()));
    model.Pump();
    REQUIRE(model.SelectedRow()->id == "a1");
    CHECK_FALSE(model.SelectId("a9"));   // not loaded yet
    ++source->generation;                // an unrelated push lands first
    model.Pump();
    source->tree[""].push_back(Row("a9"));
    ++source->generation;
    model.Pump();
    CHECK(model.SelectedRow()->id == "a9");

    // Filtered out, a push lands, then the filter lets it in again.
    model.SetText("1");
    model.Pump();
    ++source->generation;
    model.Pump();
    model.SetText("");
    model.Pump();
    CHECK(model.SelectedRow()->id == "a9");
}

TEST_CASE("list: lazy children unfold, fold, and page under their parent", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a-root", true), Row("a-leaf")};
    source->tree["a-root"] = Numbered("a-kid", 3, /*children=*/false);
    ListModel model(source, Paged(2));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-root", "a-leaf"});
    source->Take();

    // → on a closed row opens it and fetches its first page, once.
    model.Unfold();
    model.Pump();
    CHECK(Ids(model) ==
          std::vector<std::string>{"a-root", "  a-kid0", "  a-kid1", "<more>", "a-leaf"});
    auto requests = source->Take();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].parent_id == "a-root");
    CHECK(requests[0].cursor.empty());
    // → again: to the first child.
    model.Unfold();
    CHECK(model.SelectedRow()->id == "a-kid0");
    // The node's "more" in view fetches its next page, under it.
    model.Viewport(10);
    requests = source->Take();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].parent_id == "a-root");
    CHECK(requests[0].cursor == "@2");
    CHECK(Ids(model) ==
          std::vector<std::string>{"a-root", "  a-kid0", "  a-kid1", "  a-kid2", "a-leaf"});
    // ← on a child: to its parent; ← again folds it; nothing is refetched
    // when it opens again.
    model.Fold();
    CHECK(model.SelectedRow()->id == "a-root");
    model.Fold();
    CHECK(Ids(model) == std::vector<std::string>{"a-root", "a-leaf"});
    model.FlipFold("a-root");
    model.Pump();
    CHECK(source->requests.empty());
    CHECK(Ids(model).size() == 5);
    // A leaf: → does nothing, ← at the top level does nothing.
    model.MoveToLast();
    model.Unfold();
    model.Fold();
    CHECK(model.SelectedRow()->id == "a-leaf");
}

TEST_CASE("list: a failed fetch is a line in its place, and a row that is its own "
          "ancestor never recurses",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a-loop", true), Row("a-bad", true)};
    source->tree["a-loop"] = {Row("a-loop", true)};   // answers itself as its child
    source->fail_parent = "a-bad";
    ListModel model(source, Paged(10));
    model.Pump();
    model.FlipFold("a-loop");
    model.FlipFold("a-bad");
    model.Pump();
    CHECK(Ids(model) ==
          std::vector<std::string>{"a-loop", "  a-loop", "a-bad", "<error boom>"});
    // The top level's own failure.
    source->fail_parent = "";
    ListModel failing(source, Paged(10));
    failing.Pump();
    CHECK(failing.Loaded());
    CHECK(failing.Error() == "boom");
    CHECK(failing.SelectedRow() == nullptr);
}

TEST_CASE("list: each scope remembers its filters, unfolded rows and cursor", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1", true), Row("a2"), Row("b3")};
    source->tree["a1"] = {Row("a1-kid")};
    ListModel model(source, Paged(10, KindToggles()));
    model.SetScope("session-1");
    model.Pump();
    model.SetToggle("b", true);
    model.Pump();
    model.Unfold();
    model.Pump();
    model.MoveToLast();
    REQUIRE(model.SelectedRow()->id == "b3");

    // Another session: the defaults.
    model.SetScope("session-2");
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a1", "a2"});
    CHECK(model.SelectedRow()->id == "a1");
    model.SetText("2");
    model.Pump();

    // Back: as it was left, the cursor on its row.
    model.SetScope("session-1");
    model.Pump();
    CHECK(model.Filter().IsOn("b"));
    CHECK(model.Filter().text.empty());
    CHECK(Ids(model) == std::vector<std::string>{"a1", "  a1-kid", "a2", "b3"});
    CHECK(model.SelectedRow()->id == "b3");
    model.SetScope("session-2");
    CHECK(model.Filter().text == "2");
    CHECK(model.Memory().filter.text == "2");
}

TEST_CASE("list: the remembered scopes are bounded, the oldest forgotten first",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1")};
    ListModel model(source, Paged(10, KindToggles()));
    model.SetScope("first");
    model.SetText("kept?");
    for (std::size_t i = 0; i <= minimal::client::kListMemoryScopes; ++i) {
        model.SetScope("s" + std::to_string(i));
    }
    model.SetScope("first");
    CHECK(model.Filter().text.empty());   // forgotten: the defaults
    // A recent one is still there.
    model.SetScope("s3");
    model.SetText("three");
    model.SetScope("first");
    model.SetScope("s3");
    CHECK(model.Filter().text == "three");
}

TEST_CASE("list: a model destroyed mid-fetch leaves its worker nothing to touch",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1")};
    std::deque<std::function<void()>> queue;
    {
        ListModel::Options options;
        options.post = [&queue](std::function<void()> job) { queue.push_back(std::move(job)); };
        ListModel model(source, std::move(options));
        model.Pump();
    }
    REQUIRE(queue.size() == 1);
    queue.front()();   // lands in a box nobody holds: no crash, no redraw
    CHECK(source->requests.size() == 1);
}

TEST_CASE("list: a refetch supersedes a page in flight for the same filter", "[list_model]") {
    // Same filter, so only the request number tells them apart: the older
    // answer, landing after the newer one, must not overwrite it.
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1")};
    std::deque<std::function<void()>> queue;
    ListModel::Options options;
    options.post = [&queue](std::function<void()> job) { queue.push_back(std::move(job)); };
    ListModel model(source, std::move(options));
    model.Pump();
    REQUIRE(queue.size() == 1);
    auto older = std::move(queue.front());
    queue.pop_front();
    // The data changes and the list refetches before the first answer ran.
    source->tree[""] = {Row("a1"), Row("a2")};
    model.Reload();
    REQUIRE(queue.size() == 1);
    queue.front()();
    queue.pop_front();
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a1", "a2"});
    source->tree[""] = {Row("stale")};
    older();   // answers with what the source holds now: must be ignored
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a1", "a2"});
}

TEST_CASE("list: the end is the cursor's to say, never a page's length", "[list_model]") {
    // A server filters after it cuts the page: a short page may have more
    // behind it, and a full one may be the last.
    class Scripted final : public minimal::client::ListDataSource {
    public:
        std::optional<ListPage> Fetch(const ListPageRequest& request, std::string&) override {
            ListPage page;
            if (request.cursor.empty()) {
                page.rows = {Row("p1-a")};   // short of the limit of 3
                page.next_cursor = "opaque-token";
            } else if (request.cursor == "opaque-token") {
                page.rows = {Row("p2-a"), Row("p2-b"), Row("p2-c")};   // full, and the last
            }
            return page;
        }
    };
    ListModel model(std::make_shared<Scripted>(), Paged(3));
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"p1-a", "<more>"});
    model.Viewport(5);
    CHECK(Ids(model) == std::vector<std::string>{"p1-a", "p2-a", "p2-b", "p2-c"});
}

TEST_CASE("list: a failed next page keeps its \"more\" for a retry, not every frame",
          "[list_model]") {
    class Flaky final : public minimal::client::ListDataSource {
    public:
        bool fail = true;
        int asked_for_more = 0;
        std::optional<ListPage> Fetch(const ListPageRequest& request, std::string& error) override {
            if (request.cursor.empty()) return PageLocally({Row("a0"), Row("a1")}, "", 1);
            ++asked_for_more;
            if (fail) {
                error = "offline";
                return std::nullopt;
            }
            return PageLocally({Row("a0"), Row("a1")}, request.cursor, 1);
        }
    };
    auto source = std::make_shared<Flaky>();
    ListModel model(source, Paged(1));
    model.Pump();
    model.Viewport(5);   // "more" in view: asked once, and it fails
    CHECK(source->asked_for_more == 1);
    CHECK(Ids(model) == std::vector<std::string>{"a0", "<error offline>", "<more>"});
    model.Viewport(5);   // not asked again on its own
    model.Viewport(5);
    CHECK(source->asked_for_more == 1);
    // The cursor stepping down onto it retries.
    source->fail = false;
    model.Move(1);
    CHECK(source->asked_for_more == 2);
    CHECK(model.SelectedRow()->id == "a1");
    CHECK(Ids(model) == std::vector<std::string>{"a0", "a1"});
}

TEST_CASE("list: a tree deeper than the cap is cut there", "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    const int levels = minimal::client::kListMaxDepth + 8;
    std::string parent;
    for (int i = 0; i < levels; ++i) {
        const std::string id = "a" + std::to_string(i);
        source->tree[parent] = {Row(id, /*children=*/true)};
        parent = id;
    }
    ListModel model(source, Paged(10));
    model.Pump();
    for (int i = 0; i < levels; ++i) model.FlipFold("a" + std::to_string(i));
    // A level lands per round, a bounded number of rounds per Pump (frame).
    for (int frame = 0; frame < levels && model.Pump(); ++frame) {
    }
    int deepest = 0;
    for (const auto& line : model.Lines()) deepest = std::max(deepest, line.depth);
    CHECK(deepest == minimal::client::kListMaxDepth - 1);
    CHECK(static_cast<int>(model.Lines().size()) == minimal::client::kListMaxDepth);
}

TEST_CASE("list: a row open by default is open until folded; the fold is remembered",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    ListRow live = Row("a-live", /*children=*/true);
    live.open_by_default = true;
    source->tree[""] = {live, Row("a-done", true)};
    source->tree["a-live"] = {Row("a-kid")};
    source->tree["a-done"] = {Row("a-old")};
    ListModel model(source, Paged(10));
    model.SetScope("unit");
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "  a-kid", "a-done"});

    // ← folds it, and it stays folded across a refetch that still answers
    // it open by default.
    model.Fold();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "a-done"});
    ++source->generation;
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "a-done"});
    CHECK(model.Memory().folded.count("a-live") == 1);
    // → opens it again.
    model.Unfold();
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "  a-kid", "a-done"});

    // The source stops answering it open (its branch finished): it folds --
    // unless the user opened it, as they just did.
    source->tree[""][0].open_by_default = false;
    ++source->generation;
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "  a-kid", "a-done"});
    model.Fold();
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "a-done"});

    // Remembered per scope, with the rest: another scope has the default
    // (open), and this one its fold back.
    model.SetScope("other");
    model.Pump();
    source->tree[""][0].open_by_default = true;
    ++source->generation;
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "  a-kid", "a-done"});
    model.SetScope("unit");
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-live", "a-done"});
}

TEST_CASE("list: a drop-down's choices are replaced in place; a choice that is gone falls back",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a1")};
    ListModel model(source, Paged(10, KindToggles()));
    model.SetScope("s1");
    model.Pump();
    model.SetChoice("scope", "three");
    model.SetScope("s2");
    model.SetChoice("scope", "two");
    model.Pump();
    source->Take();

    // "two" stays: nothing refetched. s1's "three" is gone: back to the first.
    model.SetChoices("scope", {{"one", "one"}, {"two", "two"}, {"four", "four"}});
    model.Pump();
    CHECK(model.Filter().ChoiceOf("scope") == "two");
    CHECK(source->Take().empty());
    const auto& filters = model.Filters();
    CHECK(filters[1].choices.size() == 3);
    model.SetScope("s1");
    CHECK(model.Filter().ChoiceOf("scope") == "one");

    // The current scope's own choice gone: back to the first, refetched.
    model.Pump();
    source->Take();
    model.SetChoice("scope", "four");
    model.Pump();
    source->Take();
    model.SetChoices("scope", {{"one", "one"}});
    model.Pump();
    CHECK(model.Filter().ChoiceOf("scope") == "one");
    CHECK_FALSE(source->Take().empty());
}

TEST_CASE("list: the keyboard steps into an unfolded node's next page, not past it",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a-root", true), Row("a-leaf")};
    source->tree["a-root"] = Numbered("a-kid", 3, /*children=*/false);
    ListModel model(source, Paged(2));
    model.Pump();
    model.Unfold();
    model.Pump();
    REQUIRE(Ids(model) ==
            std::vector<std::string>{"a-root", "  a-kid0", "  a-kid1", "<more>", "a-leaf"});
    model.Move(2);   // a-kid1
    REQUIRE(model.SelectedRow()->id == "a-kid1");
    model.Move(1);   // its node's next page, not a-leaf below it
    CHECK(model.SelectedRow()->id == "a-kid2");

    // A page that lands later: the cursor waits on the last loaded row.
    std::deque<std::function<void()>> queue;
    auto options = Paged(2);
    options.post = [&queue](std::function<void()> job) { queue.push_back(std::move(job)); };
    ListModel queued(source, std::move(options));
    const auto drain = [&] {
        queued.Pump();   // asks for what is wanted
        while (!queue.empty()) {
            queue.front()();
            queue.pop_front();
        }
        queued.Pump();
    };
    drain();
    queued.Unfold();
    drain();
    queued.Move(2);
    REQUIRE(queued.SelectedRow()->id == "a-kid1");
    queued.Move(1);
    CHECK(queued.SelectedRow()->id == "a-kid1");
    // A second press while the page is still on its way waits too: it
    // stepped past the loading line onto a-leaf.
    queued.Move(1);
    CHECK(queued.SelectedRow()->id == "a-kid1");
    drain();
    queued.Move(1);
    CHECK(queued.SelectedRow()->id == "a-kid2");
}

TEST_CASE("list: rows the cursor cannot rest on do not hide the next page from it",
          "[list_model]") {
    // A page ending in a group label before its "more": Down stopped on the
    // last row and the rows behind "more" were out of the keyboard's reach.
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a0"), Row("a-label", false, false), Row("a2"), Row("a3")};
    ListModel model(source, Paged(2));
    model.Pump();
    REQUIRE(Ids(model) == std::vector<std::string>{"a0", "a-label", "<more>"});
    model.Move(1);
    CHECK(model.SelectedRow()->id == "a2");

    // A first page of labels only: nothing to select, and Down fetches on.
    auto notes = std::make_shared<FakeSource>();
    notes->tree[""] = {Row("a-n0", false, false), Row("a-n1", false, false), Row("a2")};
    ListModel labels(notes, Paged(2));
    labels.Pump();
    REQUIRE(labels.SelectedRow() == nullptr);
    labels.Move(1);
    REQUIRE(labels.SelectedRow() != nullptr);
    CHECK(labels.SelectedRow()->id == "a2");
}

TEST_CASE("list: a scope returned to gets its cursor and scroll past the first page back",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = Numbered("a", 12);
    ListModel model(source, Paged(4));
    model.SetScope("one");
    model.Pump();
    model.Move(9);   // into the third page
    REQUIRE(model.SelectedRow()->id == "a9");
    const int scroll = model.Viewport(3).first;
    REQUIRE(scroll > 0);

    model.SetScope("two");
    model.Pump();
    (void)model.Viewport(3);   // a frame on the other scope
    model.SetScope("one");
    (void)model.Viewport(3);   // a frame before its page lands keeps the scroll
    model.Pump();
    REQUIRE(model.SelectedRow() != nullptr);
    CHECK(model.SelectedRow()->id == "a9");
    CHECK(model.Viewport(3).first == scroll);
}

TEST_CASE("list: a scope's restore survives leaving it, or a refresh, before it lands",
          "[list_model]") {
    // Rows past the first page are asked for again on return: left again
    // before that page landed, the count was overwritten with 0; refreshed
    // before it landed, the refetch asked one page and the rest were gone.
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = Numbered("a", 12);
    std::deque<std::function<void()>> queue;
    ListModel::Options options = Paged(4);
    options.post = [&queue](std::function<void()> job) { queue.push_back(std::move(job)); };
    ListModel model(source, std::move(options));
    const auto drain = [&] {
        while (!queue.empty()) {
            auto job = std::move(queue.front());
            queue.pop_front();
            job();
        }
        model.Pump();
    };
    model.SetScope("one");
    model.Pump();
    drain();
    // Down into the third page (a key at a page still on its way waits).
    for (int i = 0; i < 20 && model.SelectedRow()->id != "a9"; ++i) {
        model.Move(1);
        drain();
    }
    REQUIRE(model.SelectedRow()->id == "a9");

    model.SetScope("two");
    drain();
    model.SetScope("one");
    model.Pump();            // the restore asked for, not landed
    model.SetScope("two");   // and left again
    drain();
    source->Take();
    model.SetScope("one");
    model.Pump();
    REQUIRE(queue.size() == 1);
    queue.front()();   // the restore's fetch runs; its answer not applied yet
    queue.pop_front();
    const auto asked = source->Take();
    REQUIRE(asked.size() == 1);
    CHECK(asked.back().limit >= 10);

    ++source->generation;   // the source changes with the restore in flight:
    model.Pump();           // the refetch supersedes it, asking as many
    drain();
    REQUIRE(model.SelectedRow() != nullptr);
    CHECK(model.SelectedRow()->id == "a9");
}

TEST_CASE("list: a node whose first page failed asks again when it is opened again",
          "[list_model]") {
    auto source = std::make_shared<FakeSource>();
    source->tree[""] = {Row("a-bad", true)};
    source->tree["a-bad"] = {Row("a-kid")};
    source->fail_parent = "a-bad";
    ListModel model(source, Paged(10));
    model.Pump();
    model.FlipFold("a-bad");
    model.Pump();
    REQUIRE(Ids(model) == std::vector<std::string>{"a-bad", "<error boom>"});
    source->fail_parent = "-";
    model.FlipFold("a-bad");   // fold
    model.FlipFold("a-bad");   // open: asked again
    model.Pump();
    CHECK(Ids(model) == std::vector<std::string>{"a-bad", "  a-kid"});
}
