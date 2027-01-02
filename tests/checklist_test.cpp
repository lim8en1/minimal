#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sqlite3.h>
#include <nlohmann/json.hpp>

#include "../plugins/server/checklist/checklist_hub.hpp"
#include "../plugins/server/checklist/endpoint.hpp"
#include "checklist_store.hpp"
#include "checklist_tool.hpp"
#include "fakes.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/plugin_rpc.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/tools/tool.hpp"
#include "../plugins/server/checklist/rpc_service.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;

// NOTE: every CHECK/CHECK_FALSE below that wraps an expression containing a
// braced initializer gets an extra paren layer -- the preprocessor splits macro
// arguments on commas INSIDE braces, and Catch2 macros are macros.

namespace {

struct Fixture {
    TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugins.db"};
    std::shared_ptr<checklist::ChecklistStore> store =
        std::make_shared<checklist::ChecklistStore>(&storage);
    std::vector<std::unique_ptr<tools::Tool>> all = checklist::MakeChecklistTools(store);
    tools::Tool* set = all[0].get();
    tools::Tool* update = all[1].get();
    tools::Tool* view = all[2].get();

    tools::ToolContext Context(const std::string& session_id = "s1") {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = session_id;
        return ctx;
    }

    // An item without a status is given "pending": the field is required,
    // and most tests are about something else.
    static nlohmann::json SetInput(std::vector<nlohmann::json> items) {
        for (auto& item : items) {
            if (item.is_object() && !item.contains("status")) item["status"] = "pending";
        }
        return nlohmann::json{{"items", std::move(items)}};
    }
    static nlohmann::json Update(std::int64_t id, const char* status, const char* text) {
        return nlohmann::json{{"id", id}, {"status", status}, {"text", text}};
    }
    static nlohmann::json Get(const std::string& session_id) {
        return nlohmann::json{{"session_id", session_id}};
    }
};

plugins::PluginRpcHandler::Reply Call(checklist::ChecklistRpcService& service,
                                      const std::string& method, const nlohmann::json& payload) {
    return service.Handle(method, payload.dump());
}

}  // namespace

// --- the tool -----------------------------------------------------------------

TEST_CASE("the checklist tools are three, one operation each", "[checklist][tool]") {
    Fixture f;
    CHECK(f.set->spec().name == "checklist_set");
    CHECK(f.update->spec().name == "checklist_update");
    CHECK(f.view->spec().name == "checklist_view");
    // Every field an operation needs is required.
    CHECK(f.set->spec().definition.input_schema["required"] == nlohmann::json{"items"});
    CHECK(f.set->spec().definition.input_schema["properties"]["items"]["items"]["required"] ==
          (nlohmann::json{"text", "status"}));
    CHECK(f.update->spec().definition.input_schema["required"] ==
          (nlohmann::json{"id", "status", "text"}));
    CHECK_FALSE(f.view->spec().definition.input_schema.contains("required"));
}

TEST_CASE("the checklist row summary says what the call does to the list",
          "[checklist][tool][tool_summary]") {
    Fixture f;
    CHECK(f.set->Summary(Fixture::SetInput({{{"text", "a"}}, {{"text", "b"}}})) == "2 items");
    CHECK(f.update->Summary(Fixture::Update(1, "completed", "a")) == "#1 -> completed");
    CHECK(f.view->Summary(nlohmann::json::object()).empty());
    CHECK(f.update->Summary({{"id", "x"}}).empty());   // never throws
    // An id Run accepts, the row names: 1.0 is item 1.
    CHECK(f.update->Summary({{"id", 1.0}, {"status", "completed"}}) == "#1 -> completed");
}

TEST_CASE("set assigns ids, stores, and renders the tasklist", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();

    const auto result =
        f.set->execute(Fixture::SetInput({{{"text", "read the code"}, {"status", "completed"}},
                                            {{"text", "write the plan"}, {"status", "in_progress"}},
                                            {{"text", "get it reviewed"}}}),
                        ctx);

    CHECK_FALSE(result.is_error);
    // Numbered by id: the model reads update's ids straight off the list.
    CHECK(result.content_text.find("1. [x] read the code") != std::string::npos);
    CHECK(result.content_text.find("2. [ ] *(in progress)* write the plan") != std::string::npos);
    CHECK(result.content_text.find("3. [ ] get it reviewed") != std::string::npos);
    CHECK(result.content_text.find("1/3 done") != std::string::npos);

    // Ids are 1-based and monotonic, so update can address them.
    const auto stored = f.store->Load("s1");
    REQUIRE(stored.size() == 3);
    CHECK(stored[0].id == 1);
    CHECK(stored[2].id == 3);
    CHECK(stored[2].status == checklist::ItemStatus::Pending);
}

TEST_CASE("update changes one item without resending the list", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "one"}}, {{"text", "two"}}}), ctx);

    const auto result = f.update->execute(Fixture::Update(2, "completed", "two"), ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text.find("2. [x] two") != std::string::npos);

    const auto stored = f.store->Load("s1");
    CHECK(stored[1].status == checklist::ItemStatus::Completed);
    CHECK(stored[0].status == checklist::ItemStatus::Pending);

    // Status and text change together.
    (void)f.update->execute(Fixture::Update(1, "pending", "BLOCKED: one"), ctx);
    CHECK(f.store->Load("s1")[0].text == "BLOCKED: one");
}

TEST_CASE("view reports the stored list, empty included", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();

    const auto empty = f.view->execute(nlohmann::json::object(), ctx);
    CHECK_FALSE(empty.is_error);
    CHECK(empty.content_text == "Checklist is empty.");

    (void)f.set->execute(Fixture::SetInput({{{"text", "only"}}}), ctx);
    const auto viewed = f.view->execute(nlohmann::json::object(), ctx);
    CHECK_FALSE(viewed.is_error);
    CHECK(viewed.content_text.find("1. [ ] only") != std::string::npos);
}

TEST_CASE("set replaces the whole list, including back to empty", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "old"}}}), ctx);

    (void)f.set->execute(Fixture::SetInput({{{"text", "new one"}}, {{"text", "new two"}}}), ctx);
    CHECK(f.store->Load("s1").size() == 2);

    (void)f.set->execute(Fixture::SetInput({}), ctx);
    CHECK(f.store->Load("s1").empty());
}

TEST_CASE("a cleared list is removed from enumeration, not stored as an empty blob",
          "[checklist][tool][invariant]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "one"}}}), ctx);
    REQUIRE_FALSE(f.store->SessionIds().empty());

    (void)f.set->execute(Fixture::SetInput({}), ctx);
    // The empty row used to linger under its key, so the `list` RPC kept
    // reporting a session whose checklist was gone.
    CHECK(f.store->SessionIds().empty());
}

TEST_CASE("item count and text length are capped", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();

    std::vector<nlohmann::json> too_many;
    for (int i = 0; i < 201; ++i) too_many.push_back({{"text", "item"}, {"status", "pending"}});
    const auto many = f.set->execute(Fixture::SetInput(std::move(too_many)), ctx);
    CHECK(many.is_error);

    const auto huge = f.set->execute(Fixture::SetInput({{{"text", std::string(5000, 'x')}}}), ctx);
    CHECK(huge.is_error);

    // Over-cap text on an update: real item, real text-length refusal.
    (void)f.set->execute(Fixture::SetInput({{{"text", "real"}}}), ctx);
    const auto updated = f.update->execute(
        nlohmann::json{{"id", 1}, {"status", "pending"}, {"text", std::string(5000, 'x')}}, ctx);
    CHECK(updated.is_error);
    CHECK(f.store->Load("s1")[0].text == "real");
}

TEST_CASE("checklists are per session", "[checklist][tool]") {
    Fixture f;
    auto ctx1 = f.Context("s1");
    auto ctx2 = f.Context("s2");
    (void)f.set->execute(Fixture::SetInput({{{"text", "session one's task"}}}), ctx1);
    (void)f.set->execute(Fixture::SetInput({{{"text", "session two's task"}}}), ctx2);

    CHECK(f.store->Load("s1").size() == 1);
    CHECK(f.store->Load("s1")[0].text == "session one's task");
    CHECK(f.store->Load("s2")[0].text == "session two's task");
    CHECK(f.store->Load("s3").empty());
}

// --- input validation: every failure is an error RESULT, never an exception ----

TEST_CASE("set refuses missing and malformed fields as error results", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();

    CHECK((f.set->execute(nlohmann::json::object(), ctx).is_error));            // no items
    CHECK((f.set->execute(nlohmann::json{{"items", 5}}, ctx).is_error));
    CHECK((f.set->execute(Fixture::SetInput({{{"status", "pending"}}}), ctx).is_error));  // no text
    CHECK((f.set->execute(Fixture::SetInput({{{"text", ""}}}), ctx).is_error));        // empty text
    CHECK((f.set->execute(Fixture::SetInput({{{"text", "two\nlines"}}}), ctx).is_error));
    CHECK((f.set->execute(Fixture::SetInput({{{"text", "x"}, {"status", 3}}}), ctx).is_error));
    // The status is required: no default for an omitted one.
    const auto no_status = f.set->execute(
        nlohmann::json{{"items", nlohmann::json::array({nlohmann::json{{"text", "x"}}})}}, ctx);
    CHECK(no_status.is_error);
    CHECK(no_status.content_text.find("status") != std::string::npos);
    CHECK(f.store->Load("s1").empty());
}

TEST_CASE("set refuses an item's id instead of dropping it", "[checklist][tool][regression]") {
    // Echoing checklist_view's list back used to drop the ids silently while
    // the list renumbered by position.
    Fixture f;
    auto ctx = f.Context();
    const auto result = f.set->execute(
        nlohmann::json{{"items", nlohmann::json::array({nlohmann::json{
                                     {"id", 3}, {"text", "a"}, {"status", "pending"}}})}},
        ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("assigned by position") != std::string::npos);
}

TEST_CASE("update validates id, fields, and existence", "[checklist][tool]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "one"}}}), ctx);

    CHECK((f.update->execute(nlohmann::json{{"status", "completed"}, {"text", "x"}}, ctx)
               .is_error));  // no id
    // Status and text are both required: neither alone is an update.
    CHECK((f.update->execute(nlohmann::json{{"id", 1}, {"status", "completed"}}, ctx).is_error));
    CHECK((f.update->execute(nlohmann::json{{"id", 1}, {"text", "one"}}, ctx).is_error));
    CHECK((f.update->execute(Fixture::Update(1, "bad", "one"), ctx).is_error));
    CHECK((f.update->execute(Fixture::Update(1, "pending", ""), ctx).is_error));
    CHECK((f.update->execute(Fixture::Update(1, "pending", "a\rb"), ctx).is_error));
    CHECK((f.update->execute(Fixture::Update(99, "completed", "x"), ctx).is_error));  // unknown id
    CHECK((f.update->execute(nlohmann::json{{"id", "1"}, {"status", "completed"}, {"text", "x"}},
                             ctx)
               .is_error));  // non-integer id
    // No refused update wrote any part of itself.
    CHECK(f.store->Load("s1")[0].status == checklist::ItemStatus::Pending);
    CHECK(f.store->Load("s1")[0].text == "one");

    // JSON Schema's integer: 1.0 is item 1; an id past int64 is no item,
    // not an exception in the result.
    CHECK_FALSE((f.update->execute(nlohmann::json{{"id", 1.0}, {"status", "pending"}, {"text", "one"}},
                                   ctx)
                     .is_error));
    CHECK((f.update->execute(nlohmann::json{{"id", 1.5}, {"status", "pending"}, {"text", "x"}}, ctx)
               .is_error));
    const auto huge = f.update->execute(
        nlohmann::json{{"id", std::numeric_limits<std::uint64_t>::max()}, {"status", "pending"},
                       {"text", "x"}},
        ctx);
    CHECK(huge.is_error);
    CHECK(huge.content_text.find("no item with id") != std::string::npos);

    // The unknown-id error names the affordance: view is how the model recovers.
    const auto miss = f.update->execute(Fixture::Update(99, "completed", "x"), ctx);
    CHECK(miss.is_error);
    CHECK(miss.content_text.find("checklist_view") != std::string::npos);
}

// --- persistence and degradation -----------------------------------------------

TEST_CASE("state survives a server restart (close and reopen the store)", "[checklist]") {
    // The store is single-writer by construction now (ExclusiveFileLock), so
    // the "restart" is simulated the way a real restart happens: the holder
    // closes first, then the reopened store reads what was persisted.
    TempDir dir;
    {
        plugins::PluginStorage storage(dir.path() / "plugins.db");
        auto store = std::make_shared<checklist::ChecklistStore>(&storage);
        auto made = checklist::MakeChecklistTools(store);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        (void)made[0]->execute(Fixture::SetInput({{{"text", "survives"}}, {{"text", "restart"}}}),
                            ctx);
    }

    plugins::PluginStorage reopened(dir.path() / "plugins.db");
    checklist::ChecklistStore fresh_store(&reopened);
    const auto items = fresh_store.Load("s1");
    REQUIRE(items.size() == 2);
    CHECK(items[0].text == "survives");
}

TEST_CASE("a host without the storage seam degrades with a clear error", "[checklist]") {
    auto null_store = std::make_shared<checklist::ChecklistStore>(nullptr);
    auto made = checklist::MakeChecklistTools(null_store);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";

    CHECK_FALSE(null_store->available());
    // Built explicitly: a single-element braced list like {{"text", "x"}} is
    // ambiguous to nlohmann and collapses to an array of an array.
    const auto item = nlohmann::json::array({nlohmann::json{{"text", "x"}, {"status", "pending"}}});
    const auto set = made[0]->execute(nlohmann::json{{"items", item}}, ctx);
    CHECK(set.is_error);
    CHECK(set.content_text.find("storage is not available") != std::string::npos);

    const auto view = made[2]->execute(nlohmann::json::object(), ctx);
    CHECK(view.is_error);
    CHECK(view.content_text.find("storage is not available") != std::string::npos);
}

TEST_CASE("a stored item without a status is corruption, not a pending item", "[checklist]") {
    // Regression: the documented strict decode defaulted a missing status.
    Fixture f;
    f.storage.Set(checklist::kStorageNamespace, "s1", R"({"items":[{"id":1,"text":"a"}]})");
    CHECK_THROWS_WITH(f.store->Load("s1"), "checklist: stored item has no status");
}

TEST_CASE("a corrupted stored row is a loud error, never a silent empty list", "[checklist]") {
    Fixture f;
    f.storage.Set(checklist::kStorageNamespace, "s1", "{not json");

    auto ctx = f.Context();
    CHECK_THROWS_AS(f.store->Load("s1"), std::runtime_error);
    const auto viewed = f.view->execute(nlohmann::json::object(), ctx);
    CHECK(viewed.is_error);
    CHECK(viewed.content_text.find("not valid JSON") != std::string::npos);
    // Prefixed once: the store's error already names the plugin.
    CHECK(viewed.content_text.rfind("checklist: stored state", 0) == 0);
    CHECK(viewed.content_text.find("checklist: checklist:") == std::string::npos);
    // The error names the way out, and the way out works: set never reads
    // the old row.
    CHECK(viewed.content_text.find("checklist_set") != std::string::npos);
    const auto reset = f.set->execute(Fixture::SetInput({{{"text", "fresh"}}, {{"text", "start"}}}), ctx);
    CHECK_FALSE(reset.is_error);
    CHECK(f.store->Load("s1").size() == 2);
}

// --- the .rpc service -----------------------------------------------------------

TEST_CASE("a storage error listing sessions is a refusal reply, not a throw", "[checklist][rpc]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "listed"}}}), ctx);
    checklist::ChecklistRpcService service(*f.store);
    // Hide the table from under the open store: Keys now fails in SQLite.
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open((f.dir.path() / "plugins.db").c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "ALTER TABLE plugin_kv RENAME TO plugin_kv_hidden;", nullptr,
                         nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    REQUIRE_THROWS(f.store->SessionIds());

    plugins::PluginRpcHandler::Reply reply;
    REQUIRE_NOTHROW(reply = Call(service, "list", nlohmann::json::object()));
    CHECK_FALSE(reply.ok);
    CHECK(reply.error.rfind("checklist: ", 0) == 0);
    CHECK(reply.error.find("checklist: checklist:") == std::string::npos);
}

TEST_CASE("ChecklistError prefixes the plugin name exactly once", "[checklist]") {
    CHECK(checklist::ChecklistError("disk full") == "checklist: disk full");
    CHECK(checklist::ChecklistError("checklist: no items") == "checklist: no items");
}

TEST_CASE("get returns the structured list a UI fetches", "[checklist][rpc]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "visible"}, {"status", "completed"}}}), ctx);

    checklist::ChecklistRpcService service(*f.store);
    const auto reply = Call(service, "get", Fixture::Get("s1"));
    CHECK(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("session_id") == "s1");
    const auto& items = body.at("items");
    REQUIRE(items.size() == 1);
    CHECK(items[0].at("id") == 1);
    CHECK(items[0].at("text") == "visible");
    CHECK(items[0].at("status") == "completed");
}

TEST_CASE("list enumerates every stored session", "[checklist][rpc]") {
    Fixture f;
    auto ctx1 = f.Context("s1");
    auto ctx2 = f.Context("s2");
    (void)f.set->execute(Fixture::SetInput({{{"text", "a"}}}), ctx1);
    (void)f.set->execute(Fixture::SetInput({{{"text", "b"}}}), ctx2);

    checklist::ChecklistRpcService service(*f.store);
    const auto reply = Call(service, "list", nlohmann::json::object());
    CHECK(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    REQUIRE(body.at("checklists").size() == 2);
}

TEST_CASE("the service validates method and payload", "[checklist][rpc]") {
    Fixture f;
    checklist::ChecklistRpcService service(*f.store);

    CHECK_FALSE((Call(service, "subscribe", nlohmann::json::object()).ok));  // streams go through the endpoint
    CHECK_FALSE((Call(service, "get", nlohmann::json::object()).ok));        // no session_id
    CHECK_FALSE((Call(service, "get", nlohmann::json{{"session_id", 5}}).ok));
    const auto bad_json = service.Handle("get", "{oops");
    CHECK_FALSE(bad_json.ok);
    CHECK(bad_json.error.find("not valid JSON") != std::string::npos);
}

TEST_CASE("a null-storage service degrades like the tool", "[checklist][rpc]") {
    auto null_store = std::make_shared<checklist::ChecklistStore>(nullptr);
    checklist::ChecklistRpcService service(*null_store);
    const auto reply = Call(service, "get", Fixture::Get("s1"));
    CHECK_FALSE(reply.ok);
    CHECK(reply.error.find("storage is not available") != std::string::npos);
}

TEST_CASE("the dispatch convention routes PluginCall to the service", "[checklist][rpc]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "routed"}}}), ctx);

    checklist::ChecklistRpcService service(*f.store);
    plugins::ServiceRegistry services;
    services.Provide(plugins::PluginRpcServiceName(checklist::kPluginName), &service);
    services.Seal();

    const auto result = plugins::DispatchPluginCall(&services, checklist::kPluginName, "get",
                                                    Fixture::Get("s1").dump());
    CHECK(result.outcome == plugins::RpcOutcome::kOk);
    const auto body = nlohmann::json::parse(result.payload);
    CHECK(body.at("items")[0].at("text") == "routed");

    // And an unknown plugin name stays NOT_FOUND through the same path.
    const auto ghost = plugins::DispatchPluginCall(&services, "ghost", "get", "{}");
    CHECK(ghost.outcome == plugins::RpcOutcome::kNotFound);
}

// --- ordering, list filter, push ------------------------------------------------

TEST_CASE("the tool is sequential so a round's set and update apply in order",
          "[checklist][tool]") {
    Fixture f;
    for (const auto& tool : f.all) CHECK_FALSE(tool->parallel_safe());
}

TEST_CASE("update validates its input before touching the stored row", "[checklist][tool]") {
    Fixture f;
    f.storage.Set(checklist::kStorageNamespace, "s1", "{not json");
    auto ctx = f.Context();
    // A bad text is reported as such, not masked by the unreadable row.
    const auto result = f.update->execute(
        nlohmann::json{{"id", 1}, {"status", "pending"}, {"text", std::string(5000, 'x')}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("capped") != std::string::npos);
}

TEST_CASE("list with session_ids answers only the named sessions that have a list",
          "[checklist][rpc]") {
    Fixture f;
    auto ctx1 = f.Context("s1");
    auto ctx2 = f.Context("s2");
    (void)f.set->execute(Fixture::SetInput({{{"text", "a"}}}), ctx1);
    (void)f.set->execute(Fixture::SetInput({{{"text", "b"}}}), ctx2);

    checklist::ChecklistRpcService service(*f.store);
    const auto reply =
        Call(service, "list", nlohmann::json{{"session_ids", {"s2", "ghost"}}});
    REQUIRE(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    REQUIRE(body.at("checklists").size() == 1);
    CHECK(body.at("checklists")[0].at("session_id") == "s2");

    CHECK_FALSE((Call(service, "list", nlohmann::json{{"session_ids", "s1"}}).ok));
    CHECK_FALSE((Call(service, "list", nlohmann::json{{"session_ids", {1}}}).ok));
}

namespace {

class RecordingSink final : public plugins::PluginSubscriptionSink {
public:
    bool Push(std::string json_payload) override {
        std::lock_guard<std::mutex> lock(mtx_);
        ++pushes_;
        if (!alive_) {
            ++refused_;
            return false;
        }
        payloads_.push_back(nlohmann::json::parse(json_payload));
        return true;
    }
    void Kill() {
        std::lock_guard<std::mutex> lock(mtx_);
        alive_ = false;
    }
    int PushCount() {
        std::lock_guard<std::mutex> lock(mtx_);
        return pushes_;
    }
    // The pushes made after Kill().
    int RefusedCount() {
        std::lock_guard<std::mutex> lock(mtx_);
        return refused_;
    }
    // The latest "checklist" push for `session_id`, if any.
    std::optional<nlohmann::json> Latest(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(mtx_);
        for (auto it = payloads_.rbegin(); it != payloads_.rend(); ++it) {
            if (it->value("type", "") == "checklist" && it->value("session_id", "") == session_id) {
                return *it;
            }
        }
        return std::nullopt;
    }
    bool SawHeartbeat() {
        std::lock_guard<std::mutex> lock(mtx_);
        for (const auto& payload : payloads_) {
            if (payload.value("type", "") == "heartbeat") return true;
        }
        return false;
    }

private:
    std::mutex mtx_;
    bool alive_ = true;
    int pushes_ = 0;
    int refused_ = 0;
    std::vector<nlohmann::json> payloads_;
};

template <typename Pred>
bool WaitUntil(Pred&& pred, std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

}  // namespace

TEST_CASE("every successful write pushes the session's list; a clear pushes []",
          "[checklist][push]") {
    Fixture f;
    checklist::ChecklistHub hub(*f.store, std::chrono::milliseconds(10),
                                std::chrono::milliseconds(1));
    auto made = checklist::MakeChecklistTools(f.store, &hub);
    auto sink = std::make_shared<RecordingSink>();
    hub.AddSink(sink);
    auto ctx = f.Context();

    (void)made[0]->execute(Fixture::SetInput({{{"text", "one"}}, {{"text", "two"}}}), ctx);
    REQUIRE(WaitUntil([&] { return sink->Latest("s1").has_value(); }));
    CHECK(sink->Latest("s1")->at("items").size() == 2);

    (void)made[1]->execute(Fixture::Update(2, "completed", "two"), ctx);
    REQUIRE(WaitUntil([&] {
        const auto latest = sink->Latest("s1");
        return latest && latest->at("items")[1].at("status") == "completed";
    }));

    (void)made[0]->execute(Fixture::SetInput({}), ctx);
    REQUIRE(WaitUntil([&] {
        const auto latest = sink->Latest("s1");
        return latest && latest->at("items").empty();
    }));

    // Idle: heartbeats keep the stream stoppable.
    CHECK(WaitUntil([&] { return sink->SawHeartbeat(); }));

    // A subscriber that went away is dropped, not pushed to forever: the push
    // it refuses is its last. A live witness shows the worker went on after
    // it -- waiting on rounds, not on sleeps a slow runner outlasts.
    auto witness = std::make_shared<RecordingSink>();
    hub.AddSink(witness);
    sink->Kill();
    REQUIRE(WaitUntil([&] { return sink->RefusedCount() >= 1; }));
    // Two more witness pushes: one round at least wholly after the refused
    // one, whether or not the refusing round had reached the witness yet.
    const int witnessed = witness->PushCount();
    REQUIRE(WaitUntil([&] { return witness->PushCount() >= witnessed + 2; }));
    CHECK(sink->RefusedCount() == 1);
    hub.Shutdown();
}

TEST_CASE("the endpoint answers calls like .rpc and serves only the changes stream",
          "[checklist][rpc]") {
    Fixture f;
    auto ctx = f.Context();
    (void)f.set->execute(Fixture::SetInput({{{"text", "routed"}}}), ctx);
    checklist::ChecklistRpcService service(*f.store);
    checklist::ChecklistHub hub(*f.store);
    checklist::ChecklistEndpoint endpoint(service, hub);

    const std::string payload = R"({"session_id": "s1"})";
    CHECK(nlohmann::json::parse(endpoint.Call("get", payload)) ==
          nlohmann::json::parse(service.Handle("get", payload).payload));
    // A refused call is an answer (PluginRefusal), never a logged fault.
    CHECK_THROWS_AS(endpoint.Call("get", "{}"), plugins::PluginRefusal);

    CHECK(endpoint.Subscribe("changes", "{}", std::make_shared<RecordingSink>()));
    CHECK_FALSE(endpoint.Subscribe("totals", "{}", std::make_shared<RecordingSink>()));
    hub.Shutdown();
    // Regression: a sink the shut-down hub dropped was still reported taken.
    CHECK_FALSE(endpoint.Subscribe("changes", "{}", std::make_shared<RecordingSink>()));
}

TEST_CASE("without storage the subscription is refused like every call",
          "[checklist][rpc][regression]") {
    // It used to attach and serve heartbeats and empty pushes.
    auto null_store = std::make_shared<checklist::ChecklistStore>(nullptr);
    checklist::ChecklistRpcService service(*null_store);
    checklist::ChecklistHub hub(*null_store);
    checklist::ChecklistEndpoint endpoint(service, hub);
    CHECK_THROWS_AS(endpoint.Subscribe("changes", "{}", std::make_shared<RecordingSink>()),
                    plugins::PluginRefusal);
    hub.Shutdown();
}

// --- a deleted session ------------------------------------------------------------

TEST_CASE("a deleted session's checklist goes with it; an ended one's stays",
          "[checklist][session_deleted]") {
    Fixture f;
    auto ctx = f.Context("s1");
    REQUIRE_FALSE(f.set->execute(Fixture::SetInput({{{"text", "a"}}}), ctx).is_error);
    auto other = f.Context("s2");
    REQUIRE_FALSE(f.set->execute(Fixture::SetInput({{{"text", "b"}}}), other).is_error);

    checklist::ChecklistHub hub(*f.store);
    {
        checklist::ChecklistHubOwner owner(hub, *f.store);
        // An ended session is resumed from the store: its list stays.
        owner.OnSessionEnded(agent::SessionInfo{"s1", "", "", 0, "", "", {}});
        CHECK(f.store->Load("s1").size() == 1);
        owner.OnSessionDeleted("s1");
        CHECK(f.store->Load("s1").empty());
        CHECK(f.store->SessionIds() == std::vector<std::string>{"s2"});
        owner.OnSessionDeleted("never-had-one");  // a no-op
    }
}

TEST_CASE("a deleted session's subscribers are told its list is gone",
          "[checklist][session_deleted][push]") {
    // Regression: the store row went, but a subscriber kept showing the list.
    Fixture f;
    auto ctx = f.Context("s1");
    REQUIRE_FALSE(f.set->execute(Fixture::SetInput({{{"text", "a"}}}), ctx).is_error);
    checklist::ChecklistHub hub(*f.store, std::chrono::milliseconds(10),
                                std::chrono::milliseconds(1));
    auto sink = std::make_shared<RecordingSink>();
    REQUIRE(hub.AddSink(sink));
    checklist::ChecklistHubOwner owner(hub, *f.store);
    owner.OnSessionDeleted("s1");
    CHECK(WaitUntil([&] {
        const auto latest = sink->Latest("s1");
        return latest && latest->at("items").empty();
    }));
}

namespace {

// The one core seam the sweep uses: ListSessions.
class ListingSupport final : public agent::SessionSupportService {
public:
    std::vector<std::string> ids;
    bool fail = false;

    std::vector<agent::SessionListing> ListSessions(const agent::SessionListQuery& query) override {
        CHECK_FALSE(query.live_only);
        if (fail) throw std::runtime_error("database is locked");
        std::vector<agent::SessionListing> out;
        for (const auto& id : ids) {
            agent::SessionListing row;
            row.session_id = id;
            out.push_back(std::move(row));
        }
        return out;
    }
    std::optional<agent::SessionLlm> LlmForSession(const std::string&) override {
        return std::nullopt;
    }
    std::optional<agent::SessionLlm> ResolveModelRef(const std::string&) override {
        return std::nullopt;
    }
    std::shared_ptr<const session::SessionReader> HistoryFor(const std::string&) override {
        return nullptr;
    }
    bool RenameSession(const std::string&, const std::string&) override { return false; }
};

}  // namespace

TEST_CASE("the first session created sweeps lists whose deletion notice was dropped",
          "[checklist][session_deleted]") {
    Fixture f;
    for (const char* id : {"kept", "orphan"}) {
        auto ctx = f.Context(id);
        REQUIRE_FALSE(f.set->execute(Fixture::SetInput({{{"text", "a"}}}), ctx).is_error);
    }
    ListingSupport support;
    support.ids = {"kept", "other"};

    // No answer is no sweep: a host that cannot list, or a listing that fails.
    ListingSupport empty;
    CHECK(checklist::SweepOrphanedLists(*f.store, &empty).swept.empty());
    // An empty listing is no answer either: the sweep is tried again.
    CHECK(checklist::SweepOrphanedLists(*f.store, &empty).retry);
    ListingSupport failing;
    failing.fail = true;
    CHECK(checklist::SweepOrphanedLists(*f.store, &failing).swept.empty());
    CHECK(checklist::SweepOrphanedLists(*f.store, &failing).retry);
    CHECK(checklist::SweepOrphanedLists(*f.store, nullptr).swept.empty());
    CHECK(f.store->SessionIds() == std::vector<std::string>{"kept", "orphan"});

    // Through the observer: once, on the first session created -- a failed
    // listing is tried again with the next one.
    plugins::ServiceRegistry services;
    services.Provide(agent::kSessionSupportServiceName, &support);
    checklist::ChecklistHub hub(*f.store);
    checklist::ChecklistHubOwner owner(hub, *f.store, &services);
    support.fail = true;
    owner.OnSessionCreated(agent::SessionInfo{"kept", "", "", 0, "", "", {}});
    CHECK(f.store->SessionIds() == std::vector<std::string>{"kept", "orphan"});
    support.fail = false;
    owner.OnSessionCreated(agent::SessionInfo{"kept", "", "", 0, "", "", {}});
    CHECK(f.store->SessionIds() == std::vector<std::string>{"kept"});

    auto later = f.Context("later");
    REQUIRE_FALSE(f.set->execute(Fixture::SetInput({{{"text", "b"}}}), later).is_error);
    owner.OnSessionCreated(agent::SessionInfo{"later", "", "", 0, "", "", {}});
    CHECK(f.store->SessionIds() == std::vector<std::string>{"kept", "later"});
}
