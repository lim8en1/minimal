// Session store, the thinking-record migration: a thinking block's named
// signature/data keys move into its opaque provider_data.

#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>

#include <map>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/llm/message.hpp"
#include "minimal/session/policy.hpp"
#include "minimal/session/session_database.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::session;
using minimal::testing::TempDir;

namespace {

// The migration's own version, named rather than derived from
// kSchemaVersion: a later migration must not move the fixture past it.
constexpr int kMigrationVersion = 15;
constexpr int kPreviousVersion = kMigrationVersion - 1;

// The default migrations before this one, for a fixture at kPreviousVersion.
OpenOptions Previous() {
    OpenOptions options;
    options.migrations.emplace();
    for (const auto& migration : DefaultMigrations()) {
        if (migration.version < kMigrationVersion) options.migrations->push_back(migration);
    }
    return options;
}

// This migration alone: run again over rows it already rewrote.
OpenOptions ThisMigrationOnly() {
    OpenOptions options;
    options.migrations.emplace();
    for (const auto& migration : DefaultMigrations()) {
        if (migration.version == kMigrationVersion) options.migrations->push_back(migration);
    }
    REQUIRE(options.migrations->size() == 1);
    REQUIRE(options.migrations->front().rewrite != nullptr);
    return options;
}

std::string RawScalar(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    std::string out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const unsigned char* text = sqlite3_column_text(stmt, 0)) {
                out = reinterpret_cast<const char*>(text);
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return out;
}

void RawExec(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    char* error = nullptr;
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
    const std::string message = error ? error : "";
    sqlite3_free(error);
    sqlite3_close(db);
    INFO(message);
    REQUIRE(rc == SQLITE_OK);
}

// Every stored JSON row, by table and id: the byte-for-byte state.
std::map<std::string, std::string> Snapshot(const std::filesystem::path& path) {
    std::map<std::string, std::string> rows;
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    for (const char* sql : {"SELECT 'm' || id, content_json FROM messages;",
                            "SELECT 'c' || id, summary_content_json FROM compactions;"}) {
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            rows[reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0))] =
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return rows;
}

std::string Quote(const std::string& text) {
    std::string out = "'";
    for (const char c : text) {
        out += c;
        if (c == '\'') out += '\'';
    }
    return out + "'";
}

// A session row as the schema before the migration has it.
std::string OldSessionRow(const std::string& session_id, const std::string& name) {
    return "INSERT INTO sessions (id, name, project_root, agent_preset, created_at, updated_at)"
           " VALUES (" + Quote(session_id) + ", " + Quote(name) + ", '/p', 'build', 1, 1);";
}

// A message row as the codec wrote it before the migration.
std::string Row(const std::string& session_id, int seq, const char* role,
                const std::vector<nlohmann::json>& blocks) {
    nlohmann::json doc = {{"role", role}};
    doc["content"] = blocks;
    return "INSERT INTO messages (session_id, seq, role, content_json, created_at) VALUES (" +
           Quote(session_id) + ", " + std::to_string(seq) + ", " + Quote(role) + ", " +
           Quote(doc.dump()) + ", " + std::to_string(seq + 1) + ");";
}

nlohmann::json Signed(const std::string& text, const std::string& signature) {
    return {{"type", "thinking"}, {"text", text}, {"signature", signature}};
}

std::vector<llm::ThinkingBlock> Thinking(const llm::Message& message) {
    std::vector<llm::ThinkingBlock> out;
    for (const auto& block : message.content) {
        if (const auto* thinking = std::get_if<llm::ThinkingBlock>(&block)) out.push_back(*thinking);
    }
    return out;
}

nlohmann::json Record(const llm::ThinkingBlock& block) {
    REQUIRE(block.provider_data.has_value());
    return nlohmann::json::parse(*block.provider_data);
}

}  // namespace

TEST_CASE("the thinking-record migration moves every block's signature and data into provider_data",
          "[session][migrations]") {
    TempDir dir;
    const auto path = dir.path() / "previous.db";
    std::string id, broken_id;
    // Past two chunks, so the chunk boundary is crossed: no row is skipped
    // or rewritten twice where one chunk ends and the next begins.
    const int bulk = (2 * kMigrationRowsPerChunk) + 3;
    {
        // A real database one version back: the default migrations up to it,
        // stamped with it (a custom list records the binary's target
        // version, not its own last).
        {
            SessionDatabase db(path, Previous());
        }
        // Raw, as rows of the old schema: the store's own insert writes
        // columns later versions added.
        id = "01OLD00000000000000000000A";
        broken_id = "01BROKEN000000000000000000";
        RawExec(path, OldSessionRow(id, "old") + OldSessionRow(broken_id, "broken"));
        RawExec(path, "PRAGMA user_version = " + std::to_string(kPreviousVersion) + ";");

        std::string sql = "BEGIN;";
        sql += Row(id, 0, "user", {{{"type", "text"}, {"text", "go"}}});
        sql += Row(id, 1, "assistant",
                   {Signed("hm", "sig-1"),
                    {{"type", "thinking"}, {"text", ""}, {"signature", nullptr}, {"data", "blob"}},
                    {{"type", "thinking"}, {"text", "unsigned"}, {"signature", nullptr}},
                    // A provider_data writer's block: only the null goes.
                    {{"type", "thinking"},
                     {"text", "r"},
                     {"signature", nullptr},
                     {"producer", "glm"},
                     {"provider_data", R"([{"type":"reasoning.text"}])"}},
                    {{"type", "text"}, {"text", "answer"}}});
        sql += Row(id, 2, "assistant",
                   {{{"type", "thinking"},
                     {"text", "stamped"},
                     {"signature", "sig-2"},
                     {"producer", "claude-x"}},
                    {{"type", "tool_use"}, {"id", "t1"}, {"name", "bash"}, {"input", {{"a", 1}}}}});
        // A text that talks about thinking is not a thinking block.
        sql += Row(id, 3, "user", {{{"type", "text"}, {"text", R"(say "thinking" and "signature")"}}});
        for (int i = 0; i < bulk; ++i) {
            sql += Row(id, 4 + i, "assistant", {Signed("t" + std::to_string(i), "s" + std::to_string(i))});
        }
        // A row nothing can read is left exactly as it is, and does not stop
        // the migration.
        sql += "INSERT INTO messages (session_id, seq, role, content_json, created_at) VALUES (" +
               Quote(broken_id) + ", 0, 'assistant', 'not json \"thinking\"', 1);";
        const nlohmann::json summary = {
            {"role", "user"},
            {"content", {Signed("summary thought", "sig-c"), {{"type", "text"}, {"text", "sum"}}}}};
        sql += "INSERT INTO compactions (session_id, boundary_seq, at_seq, summary_content_json,"
               " created_at) VALUES (" + Quote(id) + ", 1, 1, " + Quote(summary.dump()) + ", 9);";
        sql += "COMMIT;";
        RawExec(path, sql);
    }
    REQUIRE(RawScalar(path, "PRAGMA user_version;") == std::to_string(kPreviousVersion));
    const auto before = Snapshot(path);

    {
        SessionDatabase db(path);
        CHECK(RawScalar(path, "PRAGMA user_version;") ==
              std::to_string(SessionDatabase::kSchemaVersion));

        const auto messages = db.LoadMessages(id);
        REQUIRE(messages.size() == static_cast<std::size_t>(4 + bulk));

        CHECK(messages[0].message.content.size() == 1);
        const auto first = Thinking(messages[1].message);
        REQUIRE(first.size() == 4);
        CHECK(messages[1].message.content.size() == 5);
        CHECK(first[0].text == "hm");
        CHECK(Record(first[0]) == nlohmann::json{{"signature", "sig-1"}});
        CHECK(first[1].text.empty());
        CHECK(Record(first[1]) == nlohmann::json{{"data", "blob"}});
        CHECK(first[2].text == "unsigned");
        CHECK_FALSE(first[2].provider_data.has_value());
        CHECK(first[3].producer == "glm");
        CHECK(first[3].provider_data == std::optional<std::string>(R"([{"type":"reasoning.text"}])"));

        const auto second = Thinking(messages[2].message);
        REQUIRE(second.size() == 1);
        CHECK(second[0].producer == "claude-x");
        CHECK(Record(second[0]) == nlohmann::json{{"signature", "sig-2"}});
        CHECK(messages[2].message.content.size() == 2);

        for (int i = 0; i < bulk; ++i) {
            const auto blocks = Thinking(messages[4 + i].message);
            REQUIRE(blocks.size() == 1);
            CHECK(blocks[0].text == "t" + std::to_string(i));
            CHECK(Record(blocks[0]) == nlohmann::json{{"signature", "s" + std::to_string(i)}});
        }

        const auto records = db.LoadCompactionRecords(id, 0, 4 + bulk);
        REQUIRE(records.size() == 1);
        const auto summary_thinking = Thinking(records[0].summary);
        REQUIRE(summary_thinking.size() == 1);
        CHECK(Record(summary_thinking[0]) == nlohmann::json{{"signature", "sig-c"}});
    }

    // Nothing else moved: the untouched rows are byte-for-byte what they
    // were, and no row anywhere still has the old keys.
    const auto after = Snapshot(path);
    REQUIRE(after.size() == before.size());
    for (const auto& [key, json] : after) {
        CAPTURE(key, json);
        const bool had_thinking = before.at(key).find(R"("type":"thinking")") != std::string::npos;
        if (!had_thinking) CHECK(json == before.at(key));
        CHECK(json.find(R"("signature":)") == std::string::npos);
        CHECK(json.find(R"("data":"blob")") == std::string::npos);
    }
    CHECK(after.at("m" + RawScalar(path, "SELECT id FROM messages WHERE session_id = " +
                                             Quote(broken_id) + ";")) ==
          R"(not json "thinking")");

    // Run again over the migrated rows (the version stamped back): a no-op.
    RawExec(path, "PRAGMA user_version = " + std::to_string(kPreviousVersion) + ";");
    { SessionDatabase again(path, ThisMigrationOnly()); }
    CHECK(RawScalar(path, "PRAGMA user_version;") ==
          std::to_string(SessionDatabase::kSchemaVersion));
    CHECK(Snapshot(path) == after);
}

TEST_CASE("the thinking-record migration keeps a block's own provider_data over stray old keys",
          "[session][migrations]") {
    // No writer ever set both; should a row have them, the record it has
    // wins and the old keys stay where they are rather than be lost.
    TempDir dir;
    const auto path = dir.path() / "previous.db";
    std::string id;
    {
        {
            SessionDatabase db(path, Previous());
        }
        id = "01OLD00000000000000000000A";
        RawExec(path, OldSessionRow(id, "old"));
        RawExec(path, "PRAGMA user_version = " + std::to_string(kPreviousVersion) + ";");
        RawExec(path, Row(id, 0, "assistant",
                          {{{"type", "thinking"},
                            {"text", "r"},
                            {"signature", "sig"},
                            {"provider_data", "kept"}}}));
    }
    SessionDatabase db(path);
    const auto messages = db.LoadMessages(id);
    REQUIRE(messages.size() == 1);
    const auto blocks = Thinking(messages[0].message);
    REQUIRE(blocks.size() == 1);
    CHECK(blocks[0].provider_data == std::optional<std::string>("kept"));
    const auto stored = nlohmann::json::parse(
        RawScalar(path, "SELECT content_json FROM messages WHERE session_id = " + Quote(id) + ";"));
    CHECK(stored.at("content")[0].at("signature") == "sig");
}
