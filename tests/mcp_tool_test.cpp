#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "minimal/mcp/naming.hpp"
#include "minimal/mcp/mcp_tool.hpp"
#include "minimal/tools/tool_registry.hpp"

using minimal::llm::ToolDefinition;
using minimal::mcp::McpCallOutcome;
using minimal::mcp::McpInvoker;
using minimal::mcp::McpResultToToolResult;
using minimal::mcp::McpTool;
using minimal::tools::Tool;
using minimal::tools::ToolContext;
using minimal::tools::ToolRegistry;
using minimal::tools::ToolResult;

namespace {

class StubInvoker : public McpInvoker {
public:
    explicit StubInvoker(McpCallOutcome outcome) : outcome_(std::move(outcome)) {}

    McpCallOutcome CallTool(std::string_view, const nlohmann::json&,
                            const minimal::tools::CancelTokenPtr&) override {
        ++calls;
        return outcome_;
    }

    int calls = 0;

private:
    McpCallOutcome outcome_;
};

nlohmann::json TextResult(const std::string& text) {
    return nlohmann::json{{"content", nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", text}}})},
                          {"isError", false}};
}

McpCallOutcome OkOutcome(const std::string& text) {
    McpCallOutcome outcome;
    outcome.ok = true;
    outcome.result = TextResult(text);
    return outcome;
}

ToolDefinition Listing(const std::string& name) {
    ToolDefinition def;
    def.name = name;
    def.description = "d";
    def.input_schema = nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};
    return def;
}

}  // namespace

TEST_CASE("McpResultToToolResult: text content and isError map through", "[mcp_tool]") {
    const ToolResult ok = McpResultToToolResult(TextResult("hello"));
    CHECK_FALSE(ok.is_error);
    CHECK(ok.content_text == "hello");

    nlohmann::json failed = TextResult("boom");
    failed["isError"] = true;
    const ToolResult err = McpResultToToolResult(failed);
    CHECK(err.is_error);
    CHECK(err.content_text == "boom");
}

TEST_CASE("McpResultToToolResult: non-text content becomes a placeholder, not silence", "[mcp_tool]") {
    nlohmann::json result = {{"content", nlohmann::json::array({
                                                  nlohmann::json{{"type", "text"}, {"text", "before "}},
                                                  nlohmann::json{{"type", "image"}, {"data", "..."}},
                                              })},
                             {"isError", false}};
    const ToolResult converted = McpResultToToolResult(result);
    CHECK(converted.content_text == "before [image content omitted]");
}

TEST_CASE("McpResultToToolResult: successful content text is capped, like the error path",
          "[mcp_tool][regression]") {
    // The bug: successful tool-result content text had no size cap, unlike
    // mcp_connection.cpp's own error-message cap (kMaxErrorMessage), even
    // though a misbehaving/malicious MCP server can return content bounded
    // only by the transport's 64 MiB HTTP cap (or effectively unbounded over
    // stdio). The agent loop's own configurable ceiling still runs
    // downstream, but building and holding an unbounded string here first is
    // an avoidable transient allocation a hostile server can force.
    const std::string huge(2 * (1 << 20), 'x');  // 2 MiB, above the 1 MiB cap
    const ToolResult converted = McpResultToToolResult(TextResult(huge));
    CHECK(converted.content_text.size() < huge.size());
    CHECK(converted.content_text.size() <= (1 << 20) + 64);  // cap + truncation marker
    CHECK(converted.content_text.ends_with("[MCP result truncated at 1 MiB; the rest was discarded]"));
}

TEST_CASE("McpResultToToolResult: the cap cuts on a character boundary and marks every loss",
          "[mcp_tool]") {
    constexpr std::size_t kCap = 1 << 20;
    const std::string marker = "\n[MCP result truncated at 1 MiB; the rest was discarded]";

    // A two-byte character straddling the cap is dropped whole.
    const std::string straddling = std::string(kCap - 1, 'x') + std::string("\xC3\xA9" "tail");
    CHECK(McpResultToToolResult(TextResult(straddling)).content_text ==
          std::string(kCap - 1, 'x') + marker);

    // Text landing exactly on the cap with items still to come: they are
    // dropped, so the marker is there although nothing was cut.
    nlohmann::json two = {{"content", nlohmann::json::array({
                               nlohmann::json{{"type", "text"}, {"text", std::string(kCap, 'x')}},
                               nlohmann::json{{"type", "text"}, {"text", "lost"}},
                           })}};
    CHECK(McpResultToToolResult(two).content_text == std::string(kCap, 'x') + marker);

    // Exactly the cap and nothing after it: whole, unmarked.
    CHECK(McpResultToToolResult(TextResult(std::string(kCap, 'x'))).content_text ==
          std::string(kCap, 'x'));
}

TEST_CASE("McpResultToToolResult: a text item without string text is malformed, not unsupported",
          "[mcp_tool]") {
    nlohmann::json result = {{"content", nlohmann::json::array({
                                  nlohmann::json{{"type", "text"}, {"text", 42}},
                                  nlohmann::json{{"type", "text"}},
                                  nlohmann::json{{"type", "hologram"}},
                              })}};
    CHECK(McpResultToToolResult(result).content_text ==
          "[malformed content item omitted][malformed content item omitted]"
          "[unsupported content type omitted]");
}

TEST_CASE("McpResultToToolResult: error result with no content is an error, not an empty success", "[mcp_tool]") {
    const ToolResult converted = McpResultToToolResult(nlohmann::json{{"isError", true}});
    CHECK(converted.is_error);
    CHECK_FALSE(converted.content_text.empty());

    // A successful call with no content is legal (void-style tools): empty
    // text, not an error.
    const ToolResult empty_ok = McpResultToToolResult(nlohmann::json{{"content", nlohmann::json::array()},
                                                                      {"isError", false}});
    CHECK_FALSE(empty_ok.is_error);

    // Anything that is not an object cannot be trusted.
    CHECK(McpResultToToolResult(nlohmann::json("string")).is_error);
}

TEST_CASE("McpTool: spec is namespaced, execute routes through the invoker", "[mcp_tool]") {
    auto invoker = std::make_shared<StubInvoker>(OkOutcome("done"));
    McpTool tool("ida", Listing("list_instances"), invoker);

    CHECK(tool.spec().name == "mcp__ida__list_instances");
    CHECK_FALSE(tool.path_confinement_supported());
    CHECK(tool.server_name() == "ida");
    CHECK(tool.bare_tool_name() == "list_instances");

    ToolContext ctx{minimal::common::DefaultLogger()};
    const ToolResult result = tool.execute(nlohmann::json::object(), ctx);
    CHECK(invoker->calls == 1);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "done");
}

TEST_CASE("McpTool: a failed call becomes an error ToolResult naming the reason", "[mcp_tool]") {
    McpCallOutcome failed;
    failed.ok = false;
    failed.error = "request timed out after 60000 ms";
    auto invoker = std::make_shared<StubInvoker>(failed);
    McpTool tool("ida", Listing("slow"), invoker);

    ToolContext ctx{minimal::common::DefaultLogger()};
    const ToolResult result = tool.execute(nlohmann::json::object(), ctx);
    CHECK(result.is_error);
    CHECK(result.content_text.find("timed out") != std::string::npos);
}

TEST_CASE("McpTool: disconnected invoker degrades to an error result", "[mcp_tool]") {
    // No invoker at all -- the manager retired the connection. The tool object
    // itself stays registered until replacement, so a call must be an error,
    // never a crash.
    McpTool tool("dead", Listing("x"), nullptr);
    ToolContext ctx{minimal::common::DefaultLogger()};
    const ToolResult result = tool.execute(nlohmann::json::object(), ctx);
    CHECK(result.is_error);
    CHECK(result.content_text ==
          "MCP server 'dead' is not available -- use another tool, or tell the user");
}

TEST_CASE("ReplaceGroupTools swaps a server's set atomically; an in-flight tool survives", "[mcp_tool]") {
    ToolRegistry registry;
    registry.ReserveNamespace("mcp__");
    auto first_invoker = std::make_shared<StubInvoker>(OkOutcome("v1"));
    auto second_invoker = std::make_shared<StubInvoker>(OkOutcome("v2"));

    std::vector<std::unique_ptr<Tool>> batch1;
    batch1.push_back(std::make_unique<McpTool>("ida", Listing("list_instances"), first_invoker));
    batch1.push_back(std::make_unique<McpTool>("ida", Listing("stop_instance"), first_invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("ida"), std::move(batch1));

    CHECK(registry.Find("mcp__ida__list_instances") != nullptr);
    REQUIRE(registry.Find("mcp__ida__stop_instance") != nullptr);

    // The ToolExecutor pattern: Find, then hold the shared_ptr across a
    // replacement. The old object must stay alive and callable -- the
    // shared_ptr IS the lifetime guarantee, so no use-after-free.
    std::shared_ptr<Tool> in_flight = registry.Find("mcp__ida__list_instances");

    // Re-discovery reports fewer tools: the stale one must leave the map.
    std::vector<std::unique_ptr<Tool>> batch2;
    batch2.push_back(std::make_unique<McpTool>("ida", Listing("list_instances"), second_invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("ida"), std::move(batch2));

    CHECK(registry.Find("mcp__ida__stop_instance") == nullptr);
    REQUIRE(registry.Find("mcp__ida__list_instances") != nullptr);
    CHECK(registry.Find("mcp__ida__list_instances") != in_flight);  // new object

    // The superseded object is still alive and callable -- no use-after-free,
    // and it still answers with ITS invoker's result.
    ToolContext ctx{minimal::common::DefaultLogger()};
    const ToolResult result = in_flight->execute(nlohmann::json::object(), ctx);
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "v1");

    // Dropping the executor's reference destroys the object: the registry no
    // longer parks superseded tools for the process lifetime.
    std::weak_ptr<Tool> weak = in_flight;
    in_flight.reset();
    CHECK(weak.expired());
}

TEST_CASE("ReplaceGroupTools removes only the named server's tools, not prefix-overlapping ones",
          "[mcp_tool]") {
    // Server "a_" is rejected by config validation now, but the registry must
    // not rely on that: McpServerOf("mcp__a___x") is "a", not "a_", so a
    // restart of "a" must leave "a_"'s tools (registered directly here,
    // bypassing validation) untouched -- the old prefix erase wiped them all.
    ToolRegistry registry;
    registry.ReserveNamespace("mcp__");
    auto invoker = std::make_shared<StubInvoker>(OkOutcome("x"));

    std::vector<std::unique_ptr<Tool>> underscore_batch;
    underscore_batch.push_back(std::make_unique<McpTool>("a_", Listing("x"), invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("a_"), std::move(underscore_batch));
    REQUIRE(registry.Find("mcp__a___x") != nullptr);

    std::vector<std::unique_ptr<Tool>> plain_batch;
    plain_batch.push_back(std::make_unique<McpTool>("a", Listing("t"), invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("a"), std::move(plain_batch));

    REQUIRE(registry.Find("mcp__a__t") != nullptr);
    CHECK(registry.Find("mcp__a___x") != nullptr);  // not collateral damage

    // An empty re-discovery of "a" still only touches "a"'s namespace.
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("a"), {});
    CHECK(registry.Find("mcp__a__t") == nullptr);
    CHECK(registry.Find("mcp__a___x") != nullptr);
}

TEST_CASE("ReplaceGroupTools: first registration wins within a batch, foreign names refused", "[mcp_tool]") {
    ToolRegistry registry;
    registry.ReserveNamespace("mcp__");
    auto invoker = std::make_shared<StubInvoker>(OkOutcome("x"));

    std::vector<std::unique_ptr<Tool>> batch;
    auto winner = std::make_unique<McpTool>("s", Listing("t"), invoker);
    Tool* winner_ptr = winner.get();
    batch.push_back(std::move(winner));
    batch.push_back(std::make_unique<McpTool>("s", Listing("t"), invoker));  // duplicate
    batch.push_back(std::make_unique<McpTool>("other", Listing("u"), invoker));  // wrong namespace
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("s"), std::move(batch));

    REQUIRE(registry.Find("mcp__s__t").get() == winner_ptr);
    CHECK(registry.Find("mcp__other__u") == nullptr);
}

TEST_CASE("ReplaceGroupTools: DefinitionsFor sees exactly the new set, sorted", "[mcp_tool]") {
    ToolRegistry registry;
    registry.ReserveNamespace("mcp__");
    auto invoker = std::make_shared<StubInvoker>(OkOutcome("x"));

    std::vector<std::unique_ptr<Tool>> zeta_batch;
    zeta_batch.push_back(std::make_unique<McpTool>("zeta", Listing("b"), invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("zeta"), std::move(zeta_batch));

    std::vector<std::unique_ptr<Tool>> alpha_batch;
    alpha_batch.push_back(std::make_unique<McpTool>("alpha", Listing("a"), invoker));
    registry.ReplaceGroupTools(minimal::mcp::McpGroup("alpha"), std::move(alpha_batch));

    const auto defs = registry.DefinitionsForGroups({minimal::mcp::McpGroup("alpha"), minimal::mcp::McpGroup("zeta")});
    REQUIRE(defs.size() == 2);
    CHECK(defs[0].name == "mcp__alpha__a");
    CHECK(defs[1].name == "mcp__zeta__b");
}
