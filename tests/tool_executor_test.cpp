#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "deadline.hpp"
#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/mcp/naming.hpp"
#include "minimal/tools/path_confinement.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using namespace minimal::testing;
using minimal::tools::PermissionMode;
using minimal::tools::PermissionRunMode;

namespace {

struct Fixture {
    tools::ToolRegistry registry;
    FakeTool* tool = nullptr;

    FakeTool& AddTool(std::string name, std::string result_text = "ok") {
        auto owned = std::make_unique<FakeTool>(std::move(name), std::move(result_text));
        FakeTool* raw = owned.get();
        registry.Register(std::move(owned));
        tool = raw;
        return *raw;
    }

    tools::ToolContext Context(std::filesystem::path root = std::filesystem::temp_directory_path()) {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = std::move(root);
        return ctx;
    }
};

std::string TextOf(const llm::ToolResultBlock& block) {
    if (block.content.empty()) return {};
    return std::get<llm::TextBlock>(block.content.front()).text;
}

}  // namespace

TEST_CASE("McpServerOf extracts the server segment", "[tool_executor][mcp]") {
    CHECK(mcp::McpServerOf("mcp__search__query") == "search");
    CHECK(mcp::McpServerOf("bash").empty());
    CHECK(mcp::McpServerOf("mcp__malformed").empty());
}

TEST_CASE("a tool setting both turn_result and turn_failure ends the turn as failed",
          "[tool_executor]") {
    // ToolResult allows one at most; a tool breaking that must not hand the
    // loop a structured result and a failure for the same turn.
    Fixture f;
    auto& tool = f.AddTool("finish");
    tool.set_turn_result({{"answer", 42}});
    tool.set_turn_failure("cannot");
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto prepared = executor.Prepare("tu1", "finish", nlohmann::json::object(), ctx);
    REQUIRE_FALSE(prepared.denial);

    std::optional<nlohmann::json> turn_result;
    std::optional<std::string> turn_failure;
    const auto block = executor.Execute(prepared, ctx, &turn_result, &turn_failure);

    CHECK_FALSE(block.is_error);
    CHECK_FALSE(turn_result.has_value());
    REQUIRE(turn_failure.has_value());
    CHECK(*turn_failure == "cannot");
}

TEST_CASE("AlwaysAllow executes without consulting the checker", "[tool_executor]") {
    Fixture f;
    f.AddTool("read");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "read", nlohmann::json::object(), ctx);

    CHECK_FALSE(block.is_error);
    CHECK(block.tool_use_id == "tu1");
    CHECK(f.tool->calls.size() == 1);
    CHECK_FALSE(checker.called);
}

TEST_CASE("a denied tool never executes", "[tool_executor]") {
    Fixture f;
    f.AddTool("write");
    AlwaysDenyPermissionChecker checker;

    const tools::PermissionPolicy policy = Rules({{"write", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "write", nlohmann::json::object(), ctx);

    CHECK(block.is_error);
    CHECK(f.tool->calls.empty());          // the point: gating happens before execution
    CHECK(checker.seen.size() == 1);
}

namespace {

class FixedResponseChecker : public tools::PermissionChecker {
public:
    explicit FixedResponseChecker(tools::PermissionResponse response)
        : response_(std::move(response)) {}
    tools::PermissionResponse check(const tools::PermissionRequest&) override { return response_; }

private:
    tools::PermissionResponse response_;
};

}  // namespace

TEST_CASE("a deny with a message carries the message into the denial result",
          "[tool_executor]") {
    Fixture f;
    f.AddTool("write");
    FixedResponseChecker checker(
        {tools::PermissionDecision::Deny, {}, "use the edit tool instead", false});
    const tools::PermissionPolicy policy = Rules({{"write", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto prepared = executor.Prepare("tu1", "write", nlohmann::json::object(), ctx);

    REQUIRE(prepared.denial.has_value());
    CHECK(prepared.denial->is_error);
    CHECK(TextOf(*prepared.denial).find("permission denied by user") != std::string::npos);
    CHECK(TextOf(*prepared.denial).find("use the edit tool instead") != std::string::npos);
    CHECK_FALSE(prepared.stop_turn);
}

TEST_CASE("deny and stop flags the prepared invocation", "[tool_executor]") {
    Fixture f;
    f.AddTool("write");
    FixedResponseChecker checker({tools::PermissionDecision::Deny, {}, {}, true});
    const tools::PermissionPolicy policy = Rules({{"write", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto prepared = executor.Prepare("tu1", "write", nlohmann::json::object(), ctx);

    REQUIRE(prepared.denial.has_value());
    CHECK(prepared.stop_turn);
    CHECK(TextOf(*prepared.denial).find("stopped the turn") != std::string::npos);
}

TEST_CASE("an allow ignores a stray deny message and stop", "[tool_executor]") {
    // Both fields refine a DENY; a client attaching them to an allow must not
    // turn it into a stop or leak text into a successful result.
    Fixture f;
    f.AddTool("write");
    FixedResponseChecker checker({tools::PermissionDecision::Allow, {}, "ignored", true});
    const tools::PermissionPolicy policy = Rules({{"write", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto prepared = executor.Prepare("tu1", "write", nlohmann::json::object(), ctx);

    CHECK_FALSE(prepared.denial.has_value());
    CHECK_FALSE(prepared.stop_turn);
}

TEST_CASE("AlwaysDeny short-circuits before reaching the checker", "[tool_executor]") {
    Fixture f;
    f.AddTool("bash");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, DenyAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);

    CHECK(block.is_error);
    CHECK_FALSE(checker.called);           // no pointless round-trip to ask about a certainty
    CHECK(f.tool->calls.empty());
}

TEST_CASE("AllowOnly run mode auto-denies rather than blocking", "[tool_executor][run_mode]") {
    // The whole reason AllowOnly exists: a headless run must not block forever on
    // a human who was never attached.
    Fixture f;
    f.AddTool("bash");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy = Rules({{"bash", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::AllowOnly);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);

    CHECK(block.is_error);
    CHECK_FALSE(checker.called);
    CHECK(f.tool->calls.empty());
}

TEST_CASE("Bypass preserves an explicit deny", "[tool_executor][run_mode]") {
    Fixture f;
    f.AddTool("bash");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, DenyAllPolicy(f.registry), {},
                                 PermissionRunMode::Bypass);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);

    CHECK(block.is_error);
    CHECK_FALSE(checker.called);
    CHECK(f.tool->calls.empty());
}

TEST_CASE("Bypass auto-approves an Ask without prompting", "[tool_executor][run_mode]") {
    Fixture f;
    f.AddTool("bash");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy = Rules({{"bash", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Bypass);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);

    CHECK_FALSE(block.is_error);
    CHECK_FALSE(checker.called);
    CHECK(f.tool->calls.size() == 1);
}

TEST_CASE("Bypass cannot write past a write deny, but still approves Ask tools",
          "[tool_executor][run_mode]") {
    // The plan-preset shape: write denied, bash left at Ask.
    Fixture f;
    auto& write = f.AddTool("write");
    auto& bash = f.AddTool("bash");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy =
        Rules({{"write", PermissionMode::AlwaysDeny}, {"bash", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Bypass);
    auto ctx = f.Context();

    CHECK(executor.Run("t1", "write", nlohmann::json::object(), ctx).is_error);
    CHECK(write.calls.empty());
    CHECK_FALSE(executor.Run("t2", "bash", nlohmann::json::object(), ctx).is_error);
    CHECK(bash.calls.size() == 1);
    CHECK_FALSE(checker.called);
}

TEST_CASE("Bypass cannot read past a deny pattern", "[tool_executor][run_mode][patterns]") {
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path() / "root");
    std::ofstream(dir.path() / "root" / ".env") << "SECRET=1";
    std::ofstream(dir.path() / "root" / "main.cpp") << "int main(){}";

    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "read", {{"**/.env", PermissionMode::AlwaysDeny}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Bypass);
    auto ctx = f.Context(dir.path() / "root");

    CHECK(executor.Run("t1", "read", {{"path", ".env"}}, ctx).is_error);
    CHECK_FALSE(executor.Run("t2", "read", {{"path", "main.cpp"}}, ctx).is_error);
}

TEST_CASE("out-of-workdir folds in and cannot loosen the tool's own mode",
          "[tool_executor][out_of_workdir]") {
    // The regression this guards: if the outside rule REPLACED the tool's own
    // rather than folding in, then write=deny + out_of_workdir=allow would
    // permit writing outside the project while denying writes inside it --
    // inverted.
    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy =
        Rules({{"write", PermissionMode::AlwaysDeny}}, /*outside=*/PermissionMode::AlwaysAllow);

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto outside = executor.Run("tu1", "write", {{"path", "/etc/hosts"}}, ctx);
    CHECK(outside.is_error);
    CHECK(f.tool->calls.empty());
}

TEST_CASE("out-of-workdir tightens an otherwise-allowed tool", "[tool_executor][out_of_workdir]") {
    Fixture f;
    auto& tool = f.AddTool("read");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy =
        Rules({{"read", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysDeny);

    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto outside = executor.Run("tu1", "read", {{"path", "/etc/hosts"}}, ctx);
    CHECK(outside.is_error);
    CHECK(f.tool->calls.empty());
}

// --- execute-time confinement re-check (TOCTOU) -------------------------------
//
// The Prepare-time classification is not a lock: between the two phases -- an
// Ask can sit on a human for minutes -- a parallel call can rename a symlink
// onto the path. Execute re-runs confine() and refuses an inside->outside
// divergence.

TEST_CASE("a path that escapes the workspace between Prepare and Execute is refused",
          "[tool_executor][toctou]") {
    testing::TempDir arena;
    std::filesystem::create_directories(arena.path() / "sub");
    std::filesystem::create_directory_symlink("sub", arena.path() / "link");

    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context(arena.path());

    auto prepared = executor.Prepare("tu1", "write", {{"path", "link"}}, ctx);
    REQUIRE_FALSE(prepared.denial);
    REQUIRE(prepared.path_confinement_checked);
    REQUIRE(prepared.was_inside_project_root);

    // The race: repoint the symlink outside the root between the phases.
    std::filesystem::remove(arena.path() / "link");
    std::filesystem::create_directory_symlink("..", arena.path() / "link");

    const auto block = executor.Execute(prepared, ctx);
    CHECK(block.is_error);
    CHECK(TextOf(block).find("escaped the workspace") != std::string::npos);
    CHECK(tool.calls.empty());
}

TEST_CASE("Execute contains a throw from the checks before the tool runs",
          "[tool_executor][regression]") {
    // The cancel check and the confinement re-check ran before execute()'s
    // try, so a throwing predicate escaped a function that NEVER THROWS.
    Fixture f;
    auto& tool = f.AddTool("read");
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    auto prepared = executor.Prepare("tu1", "read", nlohmann::json::object(), ctx);
    REQUIRE_FALSE(prepared.denial);
    ctx.is_cancelled = []() -> bool { throw std::runtime_error("predicate broke"); };

    llm::ToolResultBlock block;
    REQUIRE_NOTHROW(block = executor.Execute(prepared, ctx));
    CHECK(block.is_error);
    CHECK(TextOf(block).find("predicate broke") != std::string::npos);
    CHECK(tool.calls.empty());
}

TEST_CASE("a path retargeted inside the workspace between Prepare and Execute is refused",
          "[tool_executor][toctou][regression]") {
    // Only inside->outside was compared: a link swapped from the approved
    // file to another one inside (a .env a rule denies) passed the re-check.
    testing::TempDir arena;
    std::ofstream(arena.path() / "notes.txt") << "n";
    std::ofstream(arena.path() / ".env") << "secret";
    std::filesystem::create_symlink("notes.txt", arena.path() / "link");

    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context(arena.path());

    auto prepared = executor.Prepare("tu1", "write", {{"path", "link"}}, ctx);
    REQUIRE_FALSE(prepared.denial);
    REQUIRE(prepared.was_inside_project_root);
    std::filesystem::remove(arena.path() / "link");
    std::filesystem::create_symlink(".env", arena.path() / "link");

    const auto block = executor.Execute(prepared, ctx);
    CHECK(block.is_error);
    CHECK(TextOf(block).find("path changed between approval and execution") != std::string::npos);
    CHECK(tool.calls.empty());

    // Unchanged, it runs.
    auto again = executor.Prepare("tu2", "write", {{"path", "link"}}, ctx);
    REQUIRE_FALSE(again.denial);
    CHECK_FALSE(executor.Execute(again, ctx).is_error);
}

TEST_CASE("a path unresolvable at Prepare that resolves by Execute is refused",
          "[tool_executor][toctou][regression]") {
    // An unresolvable path (a link loop) left nothing to compare, so a loop
    // swapped for a link to .env after the approval ran unchecked.
    testing::TempDir arena;
    std::ofstream(arena.path() / ".env") << "secret";
    std::filesystem::create_symlink("loop_b", arena.path() / "link");
    std::filesystem::create_symlink("link", arena.path() / "loop_b");

    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context(arena.path());

    auto prepared = executor.Prepare("tu1", "write", {{"path", "link"}}, ctx);
    REQUIRE_FALSE(prepared.denial);
    std::filesystem::remove(arena.path() / "link");
    std::filesystem::create_symlink(".env", arena.path() / "link");

    const auto block = executor.Execute(prepared, ctx);
    CHECK(block.is_error);
    CHECK(TextOf(block).find("path changed between approval and execution") != std::string::npos);
    CHECK(tool.calls.empty());
}

TEST_CASE("Execute does not second-guess a Prepare-time outside classification",
          "[tool_executor][toctou]") {
    // Only a DIVERGENCE is refused. The out-of-workdir fold already priced an
    // outside path in at Prepare (possibly allowing it, when the operator set
    // out_of_workdir=allow); re-denying it at execute time would override that.
    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();

    auto prepared = executor.Prepare("tu1", "write", {{"path", "/etc/hosts"}}, ctx);
    REQUIRE_FALSE(prepared.denial);
    REQUIRE(prepared.path_confinement_checked);
    REQUIRE_FALSE(prepared.was_inside_project_root);

    const auto block = executor.Execute(prepared, ctx);
    CHECK_FALSE(block.is_error);
    CHECK(tool.calls.size() == 1);
}

TEST_CASE("a path unresolvable at execute time fails closed against a recorded inside",
          "[tool_executor][toctou]") {
    testing::TempDir arena;
    std::filesystem::create_directories(arena.path() / "sub");

    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context(arena.path());

    auto prepared = executor.Prepare("tu1", "write", {{"path", "sub"}}, ctx);
    REQUIRE(prepared.was_inside_project_root);

    // The swap this time leaves the path impossible to place at all: a
    // self-referential symlink loop. Unresolvable counts as outside.
    std::filesystem::remove(arena.path() / "sub");
    std::filesystem::create_directory_symlink("sub", arena.path() / "sub");

    const auto block = executor.Execute(prepared, ctx);
    CHECK(block.is_error);
    CHECK(tool.calls.empty());
}

TEST_CASE("MCP tools resolve per-server, not per-tool", "[tool_executor][mcp]") {
    Fixture f;
    f.AddTool("mcp__search__query");
    UnreachablePermissionChecker checker;

    mcp::McpPermissionPolicy mcp;
    mcp.default_mode = PermissionMode::AlwaysDeny;
    mcp.per_server["search"] = PermissionMode::AlwaysAllow;

    // The policy's own rule says Ask; the claiming MCP model must win for an
    // mcp__-prefixed name rather than falling through to it.
    const tools::PermissionPolicy policy = Rules({{"mcp__search__query", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, policy,
                                 tools::PermissionModels{mcp::BindMcpPermissionModel(mcp)},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "mcp__search__query", nlohmann::json::object(), ctx);

    CHECK_FALSE(block.is_error);
    CHECK_FALSE(checker.called);
    CHECK(f.tool->calls.size() == 1);
}

// --- consent scoping ---------------------------------------------------------
//
// Session grants exist to stop an `Ask` policy from asking about the same binary
// forty times. They are not a security boundary: a grant is blanket permission
// for its key, and for bash a disclosure is only ever a lower bound.

namespace {

tools::PermissionDisclosure Disclosing(std::vector<std::string> keys, bool complete = true) {
    tools::PermissionDisclosure disclosure;
    disclosure.summary = "summary";
    disclosure.complete = complete;
    for (auto& key : keys) disclosure.grants.push_back(tools::GrantOffer{key, key + " *"});
    return disclosure;
}

tools::PermissionPolicy AskBashPolicy() {
    return Rules({{"bash", PermissionMode::Ask}});
}

}  // namespace

TEST_CASE("a granted key silences later prompts for the same invocation",
          "[tool_executor][grants]") {
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK_FALSE(executor.Run("tu2", "bash", {{"command", "git log"}}, ctx).is_error);

    CHECK(checker.seen.size() == 1);  // the second invocation never asked
    CHECK(f.tool->calls.size() == 2);
}

TEST_CASE("a grant outlives a preset switch until it is revoked",
          "[tool_executor][grants]") {
    // Grants are the session's, not the preset's: SetPolicies keeps them, and
    // /permissions revoke drops one or all.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK(executor.granted_keys().empty());  // a session starts with none
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(executor.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});

    executor.SetPolicies(AskBashPolicy(), {});
    CHECK(executor.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});
    CHECK_FALSE(executor.Run("tu2", "bash", {{"command", "git log"}}, ctx).is_error);
    CHECK(checker.seen.size() == 1);  // the grant answered

    CHECK_FALSE(executor.RevokeGrant("bash:/usr/bin/other"));
    CHECK(executor.RevokeGrant("bash:/usr/bin/git"));
    CHECK(executor.granted_keys().empty());
    CHECK_FALSE(executor.Run("tu3", "bash", {{"command", "git log"}}, ctx).is_error);
    CHECK(checker.seen.size() == 2);  // asked again
    CHECK(executor.RevokeAllGrants() == 1);
    CHECK(executor.granted_keys().empty());
}

TEST_CASE("a grant minted in one session of a unit answers the same ask in another",
          "[tool_executor][grants][unit]") {
    // One approval "for this run" covers every session of the unit: the
    // executors share their unit's set. A unit of its own shares nothing.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker root_checker;
    UnreachablePermissionChecker child_checker;
    GrantingPermissionChecker stranger_checker;
    const auto unit = std::make_shared<tools::GrantSet>();
    tools::ToolExecutor root(f.registry, root_checker, AskBashPolicy(), {},
                             PermissionRunMode::Normal, nullptr, unit);
    tools::ToolExecutor child(f.registry, child_checker, AskBashPolicy(), {},
                              PermissionRunMode::Normal, nullptr, unit);
    tools::ToolExecutor stranger(f.registry, stranger_checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(root.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);
    REQUIRE(root_checker.seen.size() == 1);
    // The child runs it unasked: the root's approval was for the run.
    CHECK_FALSE(child.Run("tu2", "bash", {{"command", "git log"}}, ctx).is_error);
    CHECK_FALSE(child_checker.called);
    CHECK(child.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});
    // Another unit holds nothing of it, and asks.
    CHECK(stranger.granted_keys().empty());
    CHECK_FALSE(stranger.Run("tu3", "bash", {{"command", "git log"}}, ctx).is_error);
    CHECK(stranger_checker.seen.size() == 1);

    // A revoke in any session of the unit is the unit's.
    CHECK(child.RevokeGrant("bash:/usr/bin/git"));
    CHECK(root.granted_keys().empty());
    CHECK(stranger.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});
}

TEST_CASE("a unit's grant answers an ask, never a deny of another session's rules",
          "[tool_executor][grants][unit]") {
    // The set is shared; each session's own preset rules are not. A grant
    // minted where bash asks does not lift a deny in a sibling.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;
    UnreachablePermissionChecker never;
    const auto unit = std::make_shared<tools::GrantSet>();
    tools::ToolExecutor asks(f.registry, checker, AskBashPolicy(), {},
                             PermissionRunMode::Normal, nullptr, unit);
    tools::ToolExecutor denies(f.registry, never, Rules({{"bash", PermissionMode::AlwaysDeny}}),
                               {}, PermissionRunMode::Normal, nullptr, unit);
    auto ctx = f.Context();
    CHECK_FALSE(asks.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(unit->Holds("bash:/usr/bin/git"));
    CHECK(denies.Run("tu2", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK_FALSE(never.called);
    CHECK(f.tool->calls.size() == 1);
}

namespace {

// Waits as a person does: until answered by hand, or released by a grant
// its unit gained meanwhile (ToolExecutor arms the release).
class WaitingChecker : public tools::PermissionChecker {
public:
    tools::PermissionResponse check(const tools::PermissionRequest& request) override {
        tools::PermissionRelease none;
        return check_releasable(request, none);
    }
    tools::PermissionResponse check_releasable(const tools::PermissionRequest&,
                                               tools::PermissionRelease& release) override {
        {
            std::lock_guard lock(mutex_);
            asking_ = true;
        }
        cv_.notify_all();
        release.Arm([this] {
            {
                std::lock_guard lock(mutex_);
                released_ = true;
            }
            cv_.notify_all();
        });
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return released_ || answered_; });
        }
        release.Disarm();
        return {tools::PermissionDecision::Allow, {}};
    }

    bool WaitAsking() {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, testing::kDefaultDeadline, [this] { return asking_; });
    }
    bool released() {
        std::lock_guard lock(mutex_);
        return released_;
    }
    void AnswerByHand() {
        {
            std::lock_guard lock(mutex_);
            answered_ = true;
        }
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool asking_ = false;
    bool released_ = false;
    bool answered_ = false;
};

// Sessions of one unit, and one of another, each with its own checker. Held
// by a shared_ptr the waiting threads keep: a failed check cannot leave them
// on a dead stack.
struct WaitingUnit {
    Fixture f;
    std::shared_ptr<tools::GrantSet> grants = std::make_shared<tools::GrantSet>();
    GrantingPermissionChecker granting;
    WaitingChecker covered_checker, partial_checker, stranger_checker;
    tools::PermissionPolicy policy = Rules({{"bash", PermissionMode::Ask},
                                            {"sh", PermissionMode::Ask}});
    std::optional<tools::ToolExecutor> root, covered, partial, stranger;

    WaitingUnit() {
        f.AddTool("bash").set_disclosure(Disclosing({"bash:/usr/bin/git"}));
        // git and rm: the git grant alone does not cover it.
        f.AddTool("sh").set_disclosure(Disclosing({"bash:/usr/bin/git", "bash:/bin/rm"}));
        root.emplace(f.registry, granting, policy, tools::PermissionModels{},
                     PermissionRunMode::Normal, nullptr, grants);
        covered.emplace(f.registry, covered_checker, policy, tools::PermissionModels{},
                        PermissionRunMode::Normal, nullptr, grants);
        partial.emplace(f.registry, partial_checker, policy, tools::PermissionModels{},
                        PermissionRunMode::Normal, nullptr, grants);
        stranger.emplace(f.registry, stranger_checker, policy, tools::PermissionModels{},
                         PermissionRunMode::Normal);
    }
};

// Gates `tool` in `executor` on a thread of its own: allowed or not.
testing::BackgroundResult<bool> GateInBackground(
    std::shared_ptr<WaitingUnit> unit, std::optional<tools::ToolExecutor> WaitingUnit::*executor,
    std::string tool) {
    return testing::RunInBackground([unit, executor, tool] {
        auto ctx = unit->f.Context();
        return !((*unit).*executor)->Prepare("tu", tool, nlohmann::json::object(), ctx).denial;
    });
}

}  // namespace

TEST_CASE("a grant answers the prompts it covers that wait elsewhere in the unit",
          "[tool_executor][grants][unit]") {
    // "allow · this run" in one session: a question another session of the
    // unit is parked on, which the new grant covers, is answered with it --
    // asking it now would not prompt. One the grant does not fully cover
    // waits, and so does the same question in another unit.
    auto unit = std::make_shared<WaitingUnit>();
    auto covered = GateInBackground(unit, &WaitingUnit::covered, "bash");
    REQUIRE(unit->covered_checker.WaitAsking());
    auto partial = GateInBackground(unit, &WaitingUnit::partial, "sh");
    REQUIRE(unit->partial_checker.WaitAsking());
    auto stranger = GateInBackground(unit, &WaitingUnit::stranger, "bash");
    REQUIRE(unit->stranger_checker.WaitAsking());

    auto ctx = unit->f.Context();
    REQUIRE_FALSE(unit->root->Prepare("tu", "bash", nlohmann::json::object(), ctx).denial);
    CHECK(unit->grants->Keys() == std::vector<std::string>{"bash:/usr/bin/git"});

    REQUIRE(covered.Ready());
    CHECK(covered.Get());
    CHECK(unit->covered_checker.released());
    // Answered with the grant, minting nothing of its own.
    CHECK(unit->grants->Keys() == std::vector<std::string>{"bash:/usr/bin/git"});

    CHECK_FALSE(partial.WaitFor(std::chrono::milliseconds(50)));
    CHECK_FALSE(unit->partial_checker.released());
    CHECK_FALSE(stranger.WaitFor(std::chrono::milliseconds(50)));
    CHECK_FALSE(unit->stranger_checker.released());
    unit->partial_checker.AnswerByHand();
    unit->stranger_checker.AnswerByHand();
    CHECK(partial.Ready());
    CHECK(stranger.Ready());
}

TEST_CASE("a grant leaves waiting a prompt that asking anew would deny",
          "[tool_executor][grants][unit][run_mode]") {
    // Allow-only, switched on while the question waits, turns an ask into a
    // deny before any grant is read: the grant does not answer it either.
    auto unit = std::make_shared<WaitingUnit>();
    auto covered = GateInBackground(unit, &WaitingUnit::covered, "bash");
    REQUIRE(unit->covered_checker.WaitAsking());
    unit->covered->SetRunMode(PermissionRunMode::AllowOnly);

    auto ctx = unit->f.Context();
    REQUIRE_FALSE(unit->root->Prepare("tu", "bash", nlohmann::json::object(), ctx).denial);
    CHECK_FALSE(covered.WaitFor(std::chrono::milliseconds(50)));
    CHECK_FALSE(unit->covered_checker.released());
    unit->covered_checker.AnswerByHand();
    CHECK(covered.Ready());
}

TEST_CASE("a grant set's watch sees each new key until it ends", "[tool_executor][grants]") {
    tools::GrantSet grants;
    int seen = 0;
    {
        const auto watching = grants.Watch([&] {
            ++seen;
            CHECK(grants.Holds("a"));   // the key is held, and the set readable
        });
        grants.Add("a");
        grants.Add("a");   // held already: nothing new
        CHECK(seen == 1);
    }
    grants.Add("b");
    CHECK(seen == 1);
}

TEST_CASE("every disclosed key must be granted, not just one",
          "[tool_executor][grants]") {
    // The invariant that stops `git status; rm -rf /` from riding in on a grant
    // for git: the check is a conjunction over everything disclosed.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);

    // Now an invocation that also reaches rm. git alone cannot cover it.
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git", "bash:/bin/rm"}));
    CHECK_FALSE(executor.Run("tu2", "bash", {{"command", "git status; rm -rf /"}}, ctx).is_error);
    CHECK(checker.seen.size() == 2);
}

TEST_CASE("an incomplete disclosure always prompts, whatever is held",
          "[tool_executor][grants]") {
    // `eval "$X"` names nothing, so there is nothing to check. Vacuous truth is
    // the trap: "no keys to verify" must not evaluate to "all keys verified".
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);
    REQUIRE(executor.granted_count() == 1);

    tool.set_disclosure(Disclosing({}, /*complete=*/false));
    CHECK_FALSE(executor.Run("tu2", "bash", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 2);

    // Same for a complete disclosure that simply named nothing.
    tool.set_disclosure(Disclosing({}, /*complete=*/true));
    CHECK_FALSE(executor.Run("tu3", "bash", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 3);
}

TEST_CASE("a prompt offers only the keys the operator does not already hold",
          "[tool_executor][grants]") {
    // `cd x; ls a | wc -l`, then `cd x; ls a | grep something`: the second
    // prompt used to re-list cd and ls -- already granted, idempotent to
    // re-confirm, pure prompt-fatigue noise. The conjunction keeps running on
    // the unfiltered disclosure (the prompt still fires while grep is
    // missing); only what is SHOWN gets filtered down to the new keys.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(
        Disclosing({"bash:/usr/bin/cd", "bash:/bin/ls", "bash:/usr/bin/wc"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "cd x; ls a | wc -l"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    CHECK(checker.seen[0].disclosure.grants.size() == 3);  // nothing held yet
    REQUIRE(executor.granted_count() == 3);

    tool.set_disclosure(
        Disclosing({"bash:/usr/bin/cd", "bash:/bin/ls", "bash:/usr/bin/grep"}));
    CHECK_FALSE(
        executor.Run("tu2", "bash", {{"command", "cd x; ls a | grep something"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 2);
    REQUIRE(checker.seen[1].disclosure.grants.size() == 1);  // grep only
    CHECK(checker.seen[1].disclosure.grants[0].key == "bash:/usr/bin/grep");

    // Every key already held: no prompt at all -- the conjunction decides,
    // not the filtered offer list.
    tool.set_disclosure(Disclosing({"bash:/usr/bin/cd", "bash:/bin/ls"}));
    CHECK_FALSE(executor.Run("tu3", "bash", {{"command", "cd x; ls"}}, ctx).is_error);
    CHECK(checker.seen.size() == 2);
    CHECK(f.tool->calls.size() == 3);
}

TEST_CASE("two offers for the same binary collapse to one prompt row",
          "[tool_executor][grants]") {
    // Different words, same binary: `ls` and `/bin/ls` both resolve to
    // bash:/bin/ls. They mint the same key, so showing two "allow /bin/ls *"
    // rows for one command was noise (and two ticks for one grant).
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/bin/ls", "bash:/usr/bin/git", "bash:/bin/ls"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "ls; git status; /bin/ls"}}, ctx).is_error);

    REQUIRE(checker.seen.size() == 1);
    REQUIRE(checker.seen[0].disclosure.grants.size() == 2);
    CHECK(checker.seen[0].disclosure.grants[0].key == "bash:/bin/ls");   // first wins
    CHECK(checker.seen[0].disclosure.grants[1].key == "bash:/usr/bin/git");
    CHECK(executor.granted_count() == 2);
}

TEST_CASE("an incomplete disclosure with all nameable keys held prompts with no offers",
          "[tool_executor][grants]") {
    // `eval x; ls` with ls already granted: the held key cannot be re-offered,
    // and the unnameable part never could be. The prompt still fires (the
    // incomplete rule) -- with zero grant checkboxes, allow-once/deny only.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/bin/ls"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "ls"}}, ctx).is_error);
    REQUIRE(executor.granted_count() == 1);

    tool.set_disclosure(Disclosing({"bash:/bin/ls"}, /*complete=*/false));
    CHECK_FALSE(executor.Run("tu2", "bash", {{"command", "eval x; ls"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 2);
    CHECK(checker.seen[1].disclosure.grants.empty());
    CHECK(executor.granted_count() == 1);  // allow-once minted nothing new
}

TEST_CASE("a checker cannot grant a key it was never shown", "[tool_executor][grants]") {
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    // Claims a grant on rm, which this invocation never disclosed.
    GrantingPermissionChecker checker({"bash:/bin/rm"});

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);

    CHECK(executor.granted_count() == 0);
}

TEST_CASE("grants are inert under AllowOnly", "[tool_executor][grants][run_mode]") {
    // A headless run cannot prompt, so no grant can ever be created -- and none
    // may be seeded from config either. That is what keeps a consent affordance
    // from becoming a persisted allowlist.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::AllowOnly);
    auto ctx = f.Context();
    CHECK(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);
    CHECK_FALSE(checker.called);
    CHECK(executor.granted_count() == 0);
}

TEST_CASE("a tool with no output still yields a non-empty result block", "[tool_executor]") {
    // `touch x` succeeds silently. An empty text block is a hard 400 on the
    // Anthropic wire format, so this is fixed centrally rather than per tool.
    Fixture f;
    f.AddTool("silent", /*result_text=*/"");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "silent", nlohmann::json::object(), ctx);

    CHECK_FALSE(block.is_error);
    REQUIRE_FALSE(block.content.empty());
    CHECK_FALSE(TextOf(block).empty());
}

TEST_CASE("a whitespace-only tool result is replaced, not passed through",
          "[tool_executor]") {
    // The wire-facing reason: a bare "\n" result is NOT empty, so the empty
    // check above lets it through -- and a strict OpenAI-compatible backend
    // (Databricks via LiteLLM: "Each message must include content or tool
    // calls") trims it to empty and 400s, wedging the session on a result
    // that is already persisted. Whitespace is treated as no output.
    Fixture f;
    f.AddTool("newliney", /*result_text=*/"\n \t");
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "newliney", nlohmann::json::object(), ctx);

    CHECK_FALSE(block.is_error);
    REQUIRE_FALSE(block.content.empty());
    CHECK(TextOf(block) == "(no output)");
}

TEST_CASE("an unknown tool is an error result, not a crash", "[tool_executor]") {
    Fixture f;
    UnreachablePermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "nope", nlohmann::json::object(), ctx);

    CHECK(block.is_error);
    CHECK(TextOf(block).find("unknown tool") != std::string::npos);
}

TEST_CASE("the executor tells the tool which invocation it is running",
          "[tool_executor]") {
    // A tool that ties follow-up work to its own call -- the subagent-spawn
    // completion is injected as a ToolResultBlock keyed to it -- reads
    // ToolContext::tool_use_id.
    struct IdCapturingTool : tools::Tool {
        const tools::ToolSpec& spec() const override { return spec_; }
        tools::ToolResult execute(const nlohmann::json&, tools::ToolContext& ctx) override {
            seen = ctx.tool_use_id;
            return {false, "ok"};
        }
        tools::ToolSpec spec_{"capture", {"capture", "captures", nlohmann::json::object()}};
        std::string seen;
    };

    Fixture f;
    auto owned = std::make_unique<IdCapturingTool>();
    auto* tool = owned.get();
    f.registry.Register(std::move(owned));
    UnreachablePermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu-42", "capture", nlohmann::json::object(), ctx).is_error);
    CHECK(tool->seen == "tu-42");
}

TEST_CASE("an aliased tool hits its permission key's per-tool deny",
          "[tool_executor][alias][invariant]") {
    // THE PERMISSION-KEY RULE. Rules are keyed by permission key, so matching
    // them on the SURFACE name would miss every aliased tool, and the model
    // would run exactly the tool the operator denied, under its alias.
    Fixture f;
    f.registry.SetAttribution("tools-x");
    f.AddTool("bash");
    f.registry.ClearAttribution();
    f.registry.ApplyAliases({{"tools-x.bash", "ssh_bash"}});
    REQUIRE(f.registry.Find("ssh_bash") != nullptr);
    f.registry.SetPermissionKeys({{"ssh_bash", "bash"}});

    UnreachablePermissionChecker checker;
    const tools::PermissionPolicy policy = Rules({{"bash", PermissionMode::AlwaysDeny}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "ssh_bash", nlohmann::json::object(), ctx);
    CHECK(block.is_error);         // denied outright
    CHECK(f.tool->calls.empty());  // never executed
    CHECK_FALSE(checker.called);   // never even consulted
}

// --- a throwing tool must still answer its call ------------------------------------------

namespace {

// Throws from whichever plugin entry point the test selects. All three are
// reachable with input the MODEL wrote, and all three used to escape Run().
class ThrowingTool : public tools::Tool {
public:
    enum class Where { Execute, Disclose };

    explicit ThrowingTool(Where where) : where_(where) {
        spec_.name = "boom";
        spec_.definition.name = spec_.name;
        spec_.definition.input_schema = nlohmann::json::object();
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext&) override {
        if (where_ == Where::Execute) throw std::runtime_error("kaboom");
        return tools::ToolResult{false, "ok"};
    }

    tools::PermissionDisclosure Disclose(const nlohmann::json&,
                                         const tools::ToolContext&) const override {
        if (where_ == Where::Disclose) throw std::runtime_error("kaboom");
        return {};
    }

private:
    tools::ToolSpec spec_;
    Where where_;
};

}  // namespace

TEST_CASE("a throwing tool is answered, not propagated", "[tool_executor][robustness]") {
    // HISTORY INTEGRITY, not politeness. The loop persists the assistant message
    // carrying the tool_use before running any tool and appends results after
    // all of them, so an escaping exception leaves an orphaned tool_use that
    // both wire formats reject -- one bad input poisons every later turn of the
    // session. Every entry point below Find() is plugin code reading model-written
    // JSON, so a throw is expected rather than exceptional.
    const auto where = GENERATE(ThrowingTool::Where::Execute, ThrowingTool::Where::Disclose);

    tools::ToolRegistry registry;
    registry.Register(std::make_unique<ThrowingTool>(where));

    AlwaysAllowPermissionChecker checker;
    // Ask reaches Disclose.
    const tools::PermissionPolicy policy = Rules({{"boom", PermissionMode::Ask}});
    tools::ToolExecutor executor(registry, checker, policy, {}, PermissionRunMode::Normal);

    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "s1";
    ctx.project_root = std::filesystem::temp_directory_path();

    llm::ToolResultBlock block;
    REQUIRE_NOTHROW(block = executor.Run("tu-42", "boom", nlohmann::json::object(), ctx));

    // The call is ANSWERED: same id, marked failed, with text. An unanswered or
    // misidentified block is the orphan this exists to prevent.
    CHECK(block.tool_use_id == "tu-42");
    CHECK(block.is_error);
    CHECK_FALSE(block.content.empty());
    CHECK(TextOf(block).find("boom") != std::string::npos);
}

// --- pattern rules ---------------------------------------------------------------

TEST_CASE("a matching bash command pattern replaces the rule's default",
          "[tool_executor][patterns]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;   // the unmatched case must reach it

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git *", PermissionMode::AlwaysAllow}}, PermissionMode::Ask);
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    // "git status" matches "git *": allow, no prompt. The command flavor
    // crosses '/' -- a command line is not a path.
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(checker.seen.empty());
    CHECK_FALSE(
        executor.Run("t2", "bash", {{"command", "git commit -m src/x.cpp"}}, ctx).is_error);
    CHECK(checker.seen.empty());

    // "rm -rf /" matches nothing: the Ask default stands, the checker is asked.
    CHECK(executor.Run("t3", "bash", {{"command", "rm -rf /"}}, ctx).is_error == false);
    CHECK(checker.seen.size() == 1);
}


TEST_CASE("the most specific matching pattern wins: a narrower ask beats a broader allow",
          "[tool_executor][patterns][invariant]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::AlwaysAllow},
                 {"git push --force *", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    // Only "git *" matches: allow, no prompt.
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(checker.seen.empty());
    // Both match: the more specific (ask) wins -- the operator's narrower
    // rule is not collapsed away by the broader one.
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "git push --force origin"}}, ctx)
                    .is_error);
    REQUIRE(checker.seen.size() == 1);
}

TEST_CASE("a deny default with an allow pattern carves out exactly that command",
          "[tool_executor][patterns]") {
    // `default: deny` + `allow: ["git status"]`: the pattern refines the
    // tool's mode, it does not sit below it.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git status", PermissionMode::AlwaysAllow}},
                PermissionMode::AlwaysDeny);
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(executor.Run("t2", "bash", {{"command", "git push"}}, ctx).is_error);
    CHECK(f.tool->calls.size() == 1);
    CHECK_FALSE(checker.called);  // neither call was a question
}

TEST_CASE("path patterns anchor at the canonical path and deny dotenv reads",
          "[tool_executor][patterns]") {
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path() / "root" / "src");
    std::filesystem::create_directories(dir.path() / "root" / ".config");
    // Real files: the confinement canonicalization must resolve them.
    std::ofstream(dir.path() / "root" / ".env") << "SECRET=1";
    std::ofstream(dir.path() / "root" / ".config" / ".env.local") << "SECRET=1";
    std::ofstream(dir.path() / "root" / "src" / "main.cpp") << "int main(){}";

    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    AddPatterns(policy, "read",
                {{"**/.env", PermissionMode::AlwaysDeny}, {"**/.env.*", PermissionMode::AlwaysDeny}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(dir.path() / "root");

    // Every depth matches "**/.env"; a suffix matches the ".env.*" rule.
    CHECK(executor.Run("t1", "read", {{"path", ".env"}}, ctx).is_error);
    CHECK(executor.Run("t2", "read", {{"path", ".config/.env.local"}}, ctx).is_error);
    CHECK(checker.called == false);   // denied before any prompt could exist
    // An ordinary source file matches nothing: the rule's default (allow).
    CHECK_FALSE(executor.Run("t3", "read", {{"path", "src/main.cpp"}}, ctx).is_error);
}

TEST_CASE("out_of_workdir patterns replace the outside mode for matching paths",
          "[tool_executor][patterns]") {
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path() / "root");
    std::filesystem::create_directories(dir.path() / "builds" / "a");
    std::ofstream(dir.path() / "builds" / "a" / "out.txt") << "x";
    std::ofstream(dir.path() / "builds" / "other.txt") << "x";
    // macOS resolves /var -> /private/var: patterns and inputs must both be
    // built from the CANONICAL base or the glob comparison silently misses.
    const auto base = std::filesystem::canonical(dir.path());
    std::filesystem::create_directories(base / "root");

    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    policy.tools["read"].outside->patterns.push_back(
        {(base / "builds" / "a" / "**").string(), PermissionMode::AlwaysAllow});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(base / "root");

    // Under the allowed subtree: the outside Ask is REPLACED by allow.
    CHECK_FALSE(
        executor.Run("t1", "read", {{"path", (base / "builds" / "a" / "out.txt").string()}},
                     ctx)
            .is_error);
    CHECK(checker.seen.empty());
    // Outside the subtree but still outside the root: the outside Ask stands.
    CHECK_FALSE(
        executor.Run("t2", "read", {{"path", (base / "builds" / "other.txt").string()}},
                     ctx)
            .is_error);
    CHECK(checker.seen.size() == 1);
}

// --- staged pattern rules (bash: per-stage matching) -------------------------------
TEST_CASE("an allow pattern requires every stage to match one (pipeline)",
          "[tool_executor][patterns][stages]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash",
                {{"git status", PermissionMode::AlwaysAllow}, {"wc *", PermissionMode::AlwaysAllow}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    // Both stages covered: runs unprompted.
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status | wc -l"},
                                            {"stages", {"git status", "wc -l"}}},
                             ctx).is_error);
    CHECK(checker.seen.empty());
    // One stage uncovered: the Ask default stands.
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "git status | tee out"},
                                            {"stages", {"git status", "tee out"}}},
                             ctx).is_error);
    CHECK(checker.seen.size() == 1);
}

TEST_CASE("an allow pattern never matches through a whole-line prefix",
          "[tool_executor][patterns][stages][invariant]") {
    // The old shape: the subject was the raw line, so "git diff *" matched
    // `git diff; make install` -- the stage conjunction closes exactly that.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git diff *", PermissionMode::AlwaysAllow}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git diff; make install"},
                                            {"stages", {"git diff", "make install"}}},
                             ctx).is_error);
    REQUIRE(checker.seen.size() == 1);  // prompted: `make install` matched nothing
}

TEST_CASE("ask and deny rules match any stage, not just the whole line",
          "[tool_executor][patterns][stages]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    UnreachablePermissionChecker deny_checker;

    tools::PermissionPolicy deny;  // only the pattern can deny
    AddPatterns(deny, "bash", {{"rm *", PermissionMode::AlwaysDeny}}, PermissionMode::AlwaysAllow);
    tools::ToolExecutor deny_executor(f.registry, deny_checker, deny, {},
                                      PermissionRunMode::Normal);
    auto ctx = f.Context();
    // The deny rule matches a stage hiding mid-pipeline: outright denial.
    CHECK(deny_executor.Run("t1", "bash", {{"command", "ls | rm -rf /"},
                                           {"stages", {"ls", "rm -rf /"}}},
                           ctx).is_error);
    CHECK_FALSE(deny_checker.called);  // denied before any prompt could exist

    // Ask: a stage-level ask rule forces the prompt despite a whole-line allow.
    AlwaysAllowPermissionChecker ask_checker;
    tools::PermissionPolicy ask;
    AddPatterns(ask, "bash", {{"git push --force *", PermissionMode::Ask}},
                PermissionMode::AlwaysAllow);
    tools::ToolExecutor ask_executor(f.registry, ask_checker, ask, {},
                                     PermissionRunMode::Normal);
    CHECK_FALSE(ask_executor.Run("t2", "bash",
                                 {{"command", "git status && git push --force origin"},
                                  {"stages", {"git status", "git push --force origin"}}},
                                 ctx).is_error);
    REQUIRE(ask_checker.seen.size() == 1);
}

TEST_CASE("staged allow does not override a matching ask or deny rule",
          "[tool_executor][patterns][stages][invariant]") {
    // Allow and ask both match the same stage: the more specific ask wins.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash",
                {{"git *", PermissionMode::AlwaysAllow},
                 {"git push --force *", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"},
                                            {"stages", {"git status"}}}, ctx).is_error);
    CHECK(checker.seen.empty());
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "git push --force origin"},
                                            {"stages", {"git push --force origin"}}},
                             ctx).is_error);
    CHECK(checker.seen.size() == 1);
}

TEST_CASE("a tool without stages keeps whole-line pattern semantics",
          "[tool_executor][patterns][stages]") {
    // The default PatternStages returns nullopt: the path-tool tests above and
    // any stage-free bash look-alike must be unchanged.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy;  // Ask: the allow pattern below must NOT apply
    AddPatterns(policy, "bash", {{"git *", PermissionMode::AlwaysAllow}}, PermissionMode::Ask);
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    // `rm -rf /` matches nothing: plain Ask. Whole-line "git *"-shape behavior
    // for ask/deny is covered by the pre-existing cases above; here the point
    // is that stage-free matching still resolves and never allows silently.
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "rm -rf /"}}, ctx).is_error);
    REQUIRE(checker.called);
}

// --- ask patterns vs session grants ------------------------------------------------

TEST_CASE("an ask pattern is never satisfied by a held grant",
          "[tool_executor][patterns][grants][invariant]") {
    // A grant is blanket per binary; an operator's `ask` pattern names ONE
    // invocation shape. The grant minted from `git status` must not carry
    // `git push --force` past `"git push *": ask`.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    bash.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::PermissionPolicy policy = AskBashPolicy();
    AddPatterns(policy, "bash", {{"git push *", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);  // the tool's ask: prompted, grant minted
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "git log"}}, ctx).is_error);
    CHECK(checker.seen.size() == 1);    // the grant satisfies the tool's ask
    CHECK_FALSE(executor.Run("t3", "bash", {{"command", "git push --force"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 2);  // ...but never a pattern ask
    // ...so that prompt offers no grant: one could never answer it.
    CHECK(checker.seen[1].disclosure.grants.empty());
}

TEST_CASE("a checker cannot grant a key a prompt offered none of",
          "[tool_executor][patterns][grants]") {
    // An ask no grant covers offers nothing, so nothing may be minted from
    // it either, whatever the checker answers.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    bash.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    tools::PermissionPolicy policy = AskBashPolicy();
    AddPatterns(policy, "bash", {{"git push *", PermissionMode::Ask}});
    // The grant of a key the prompt did not offer, as a hostile checker sends.
    FixedResponseChecker hostile({tools::PermissionDecision::Allow, {"bash:/usr/bin/git"}});
    tools::ToolExecutor executor(f.registry, hostile, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git push origin"}}, ctx).is_error);
    CHECK(executor.granted_count() == 0);
}

TEST_CASE("an outside ask pattern is never satisfied by a held grant",
          "[tool_executor][patterns][grants][invariant]") {
    // The out_of_workdir rule's ask pattern is the same demand to be asked
    // about that path as a call-rule one: a grant minted from an earlier
    // outside read must not carry a read of a path the pattern names.
    testing::TempDir dir;
    const auto base = std::filesystem::canonical(dir.path());
    std::filesystem::create_directories(base / "root");
    std::filesystem::create_directories(base / "shared");
    std::filesystem::create_directories(base / "keys");

    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    read.set_disclosure(Disclosing({"read:outside"}));
    GrantingPermissionChecker checker;

    tools::PermissionPolicy policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    policy.tools["read"].outside->patterns.push_back(
        {(base / "keys" / "**").string(), PermissionMode::Ask});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(base / "root");

    CHECK_FALSE(
        executor.Run("t1", "read", {{"path", (base / "shared" / "a").string()}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);  // outside ask: prompted, grant minted
    CHECK_FALSE(
        executor.Run("t2", "read", {{"path", (base / "shared" / "b").string()}}, ctx).is_error);
    CHECK(checker.seen.size() == 1);  // the grant answers the rule's own ask
    CHECK_FALSE(
        executor.Run("t3", "read", {{"path", (base / "keys" / "id").string()}}, ctx).is_error);
    CHECK(checker.seen.size() == 2);  // ...never the pattern's
}

TEST_CASE("outside patterns alone still get a walk its per-file check",
          "[tool_executor][patterns][out_of_workdir]") {
    // Only pattern rules tell one file from another, and the per-file check
    // is skipped when a tool has none. Out_of_workdir patterns count: with
    // only those, an outside walk would otherwise read every file.
    Fixture f;
    auto& grep = f.AddTool("grep");
    grep.set_path_key("path");
    AlwaysAllowPermissionChecker checker;
    tools::PermissionPolicy policy =
        Rules({{"grep", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysAllow);
    tools::ToolExecutor plain(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(plain.Prepare("t1", "grep", {{"path", "/tmp"}}, ctx).path_permitted);

    policy.tools["grep"].outside->patterns.push_back({"/etc/**", PermissionMode::AlwaysDeny});
    tools::ToolExecutor patterned(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    const auto prepared = patterned.Prepare("t2", "grep", {{"path", "/tmp"}}, ctx);
    REQUIRE(prepared.path_permitted);
    CHECK_FALSE(prepared.path_permitted("/etc/passwd"));
}

TEST_CASE("an unresolved outside path is judged by the outside rule's patterns too",
          "[tool_executor][patterns][out_of_workdir]") {
    // A path that cannot be resolved could be any path: with `default: allow`
    // and a deny pattern, letting it through on the mode alone would let it
    // reach exactly what the deny names.
    testing::TempDir dir;
    const auto base = std::filesystem::canonical(dir.path());
    std::filesystem::create_directories(base / "root");
    std::filesystem::create_directory_symlink("loop", base / "root" / "loop");

    Fixture f;
    auto& write = f.AddTool("write");
    write.set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy =
        Rules({{"write", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysAllow);
    policy.tools["write"].outside->patterns.push_back({"/etc/**", PermissionMode::AlwaysDeny});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(base / "root");

    const auto block = executor.Run("t1", "write", {{"path", "loop/x"}}, ctx);
    CHECK(block.is_error);
    CHECK(write.calls.empty());
    // A resolved outside path the pattern does not name is still allowed.
    CHECK_FALSE(
        executor.Run("t2", "write", {{"path", (base / "elsewhere").string()}}, ctx).is_error);
}

// --- policy swap ---------------------------------------------------------------------

TEST_CASE("SetPolicies replaces the gate a preset switch installs",
          "[tool_executor][policy]") {
    Fixture f;
    f.AddTool("write");
    AlwaysAllowPermissionChecker checker;

    const tools::PermissionPolicy build = Rules({{"write", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, build, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("t1", "write", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 1);

    executor.SetPolicies(Rules({{"write", PermissionMode::AlwaysDeny}}), {});
    CHECK(executor.Run("t2", "write", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 1);  // denied by policy, never prompted
}

// --- MCP per-tool rules ------------------------------------------------------------

TEST_CASE("an MCP tool's per-tool rule refines its server's mode",
          "[tool_executor][mcp]") {
    Fixture f;
    f.AddTool("mcp__gh__get_issue");
    f.AddTool("mcp__gh__delete_repo");
    AlwaysAllowPermissionChecker checker;

    mcp::McpPermissionPolicy mcp;  // default_mode: ask
    mcp.preset_tools["mcp__gh__get_issue"] = PermissionMode::AlwaysAllow;
    tools::ToolExecutor executor(f.registry, checker, tools::PermissionPolicy{},
                                 tools::PermissionModels{mcp::BindMcpPermissionModel(mcp)},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "mcp__gh__get_issue", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.empty());  // the tool rule allows it
    CHECK_FALSE(
        executor.Run("t2", "mcp__gh__delete_repo", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 1);  // the server's ask stands
}

TEST_CASE("an operator MCP tool allow cannot widen a preset's per-server deny",
          "[tool_executor][mcp]") {
    // The layering every slice follows: the preset layer beats the
    // operator's, whatever level each speaks at -- a preset's `gh: deny` is
    // not undone by the operator's rule on one of gh's tools.
    mcp::McpPermissionPolicy preset_denies;
    preset_denies.operator_tools["mcp__gh__get_issue"] = PermissionMode::AlwaysAllow;
    preset_denies.per_server["gh"] = PermissionMode::AlwaysDeny;
    CHECK(mcp::ResolveMcpToolMode(preset_denies, "gh", "mcp__gh__get_issue") ==
          PermissionMode::AlwaysDeny);

    mcp::McpPermissionPolicy preset_silent;  // preset silent on gh: the operator's rule
    preset_silent.operator_tools["mcp__gh__get_issue"] = PermissionMode::AlwaysAllow;
    CHECK(mcp::ResolveMcpToolMode(preset_silent, "gh", "mcp__gh__get_issue") ==
          PermissionMode::AlwaysAllow);
}

// --- explanations ------------------------------------------------------------------

TEST_CASE("a denial tells the model the rule, the operator where it is written",
          "[tool_executor][explain]") {
    Fixture f;
    auto& write = f.AddTool("write");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy;
    policy.tools["write"].call =
        tools::ModeRule{PermissionMode::AlwaysDeny, {}, "plugins.d/tools-fs.json"};
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    LogCapture log;
    const auto block = executor.Run("t1", "write", nlohmann::json::object(), ctx);
    REQUIRE(block.is_error);
    CHECK(TextOf(block) == "permission denied for tool: write (a rule denies `write`)");
    // The operator's log keeps where the rule is written.
    CHECK(log.Count("denied 'write': plugins.d/tools-fs.json: write=deny") == 1);
    CHECK(TextOf(block).find("plugins.d") == std::string::npos);
    CHECK(TextOf(block).find("write=deny") == std::string::npos);

    const auto verdict = executor.Explain(write, nlohmann::json::object(), ctx);
    CHECK(verdict.reason == "plugins.d/tools-fs.json: write=deny");
    CHECK(verdict.model_reason == "a rule denies `write`");
}

TEST_CASE("a project preset's narrowing reaches the model without the preset",
          "[tool_executor][explain]") {
    Fixture f;
    auto& write = f.AddTool("write");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy;
    policy.tools["write"].call = tools::ModeRule{PermissionMode::AlwaysAllow, {}, "preset"};
    auto floor = std::make_shared<tools::PermissionPolicy>();
    floor->tools["write"].call =
        tools::ModeRule{PermissionMode::AlwaysDeny, {}, "plugins.d/tools-fs.json"};
    policy.operator_only = floor;
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto verdict = executor.Explain(write, nlohmann::json::object(), ctx);
    CHECK(verdict.mode == PermissionMode::AlwaysDeny);
    CHECK(verdict.reason == "project preset may only narrow: plugins.d/tools-fs.json: write=deny");
    CHECK(verdict.model_reason == "a rule denies `write`");
}

TEST_CASE("a prompt carries the rule that made it ask", "[tool_executor][explain]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git push *", PermissionMode::Ask}}, PermissionMode::AlwaysAllow);
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git push origin"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    CHECK(checker.seen[0].reason == "pattern `git push *`=ask");
}

TEST_CASE("Explain names folds and run modes", "[tool_executor][explain]") {
    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    UnreachablePermissionChecker checker;
    auto ctx = f.Context();
    const nlohmann::json outside = {{"path", "/etc/hosts"}};

    // read allow, outside the project ask.
    const tools::PermissionPolicy policy = Rules({{"read", PermissionMode::AlwaysAllow}});
    tools::ToolExecutor normal(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    const auto asked = normal.Explain(read, outside, ctx);
    CHECK(asked.mode == PermissionMode::Ask);
    CHECK(asked.reason == "outside the project: test: read outside the project=ask");
    CHECK(asked.model_reason ==
          "outside the project: a rule asks the user about `read` outside the project");

    tools::ToolExecutor headless(f.registry, checker, policy, {}, PermissionRunMode::AllowOnly);
    const auto denied = headless.Explain(read, outside, ctx);
    CHECK(denied.mode == PermissionMode::AlwaysDeny);
    CHECK(denied.reason.rfind("run mode allow-only", 0) == 0);
    // The model is told what it means, not the run mode's name.
    CHECK(denied.model_reason.find("run mode") == std::string::npos);
    CHECK(denied.model_reason.find("needs approval is denied") != std::string::npos);
}

namespace {

// A tool with a closed or open schema, counting its runs.
class SchemaTool : public tools::Tool {
public:
    explicit SchemaTool(bool closed) {
        spec_.name = "shaped";
        spec_.definition.name = "shaped";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties", {{"path", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}}},
            {"required", nlohmann::json::array({"path"})}};
        if (closed) spec_.definition.input_schema["additionalProperties"] = false;
    }
    const tools::ToolSpec& spec() const override { return spec_; }
    tools::ToolResult execute(const nlohmann::json&, tools::ToolContext&) override {
        ++runs;
        return {.content_text = "ran"};
    }
    int runs = 0;

private:
    tools::ToolSpec spec_;
};

}  // namespace

TEST_CASE("a field a closed schema does not declare is refused before the call, named",
          "[tool_executor][arguments]") {
    for (const bool closed : {true, false}) {
        INFO("closed: " << closed);
        tools::ToolRegistry registry;
        auto owned = std::make_unique<SchemaTool>(closed);
        auto* tool = owned.get();
        registry.Register(std::move(owned));
        AlwaysAllowPermissionChecker checker;
        const tools::PermissionPolicy policy = Rules({{"shaped", PermissionMode::AlwaysAllow}});
        tools::ToolExecutor executor(registry, checker, policy, {}, PermissionRunMode::Normal);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "s1";
        ctx.project_root = std::filesystem::temp_directory_path();

        const auto block = executor.Run("tu-1", "shaped",
                                        {{"path", "a"}, {"run_in_background", true}}, ctx);
        if (closed) {
            CHECK(block.is_error);
            const auto& text = std::get<llm::TextBlock>(block.content.front()).text;
            CHECK(text.find("`run_in_background` is not a field of shaped") != std::string::npos);
            CHECK(text.find("shaped takes path; optional: limit") != std::string::npos);
            CHECK(tool->runs == 0);
        } else {
            // An open schema lets it through: the tool sees what it sees.
            CHECK_FALSE(block.is_error);
            CHECK(tool->runs == 1);
        }
    }
}

// --- ask causes ----------------------------------------------------------------
//
// An ask carries every step of the gate that resolved to ask, as structure an
// advisor can read (AskCause), and the project root the paths are outside of.

namespace {

using Kind = tools::AskCause::Kind;

// A command tool that also names the files it writes and reads beyond its
// subject, like bash's redirects and known readers: `writes`/`reads` are
// placed paths, `computed_write` a write whose path the shell computes.
class FileNamingTool : public FakeTool {
public:
    FileNamingTool() : FakeTool("shell") { set_command_subject(true); }
    std::string_view write_rule() const override { return "shell_redirect"; }
    std::string_view read_rule() const override { return "shell_read"; }
    FileWrites WritesFiles(const nlohmann::json& input, const tools::ToolContext&) const override {
        FileWrites writes;
        for (const auto& p : input.value("writes", nlohmann::json::array())) {
            writes.paths.emplace_back(p.get<std::string>());
        }
        writes.unresolved = input.value("computed_write", false);
        return writes;
    }
    FileReads ReadsFiles(const nlohmann::json& input, const tools::ToolContext&) const override {
        FileReads reads;
        for (const auto& p : input.value("reads", nlohmann::json::array())) {
            reads.paths.emplace_back(p.get<std::string>());
        }
        return reads;
    }
};

// A tool whose own narrowing asks about every input.
class NarrowingTool : public FakeTool {
public:
    NarrowingTool() : FakeTool("skill") {}
    std::optional<PermissionMode> mode_override_for(const nlohmann::json&,
                                                    const tools::ToolContext&) const override {
        return PermissionMode::Ask;
    }
};

// A project directory and a file beside it, outside the project.
struct OutsideLayout {
    TempDir dir;
    std::filesystem::path root = dir.path() / "project";
    std::filesystem::path outside = dir.path() / "elsewhere" / "notes.txt";
    OutsideLayout() { std::filesystem::create_directories(root); }
    // The outside file as the gate places it (symlinks resolved: /tmp on macOS).
    std::filesystem::path placed() const {
        return tools::confine(root, outside.string(), /*must_exist=*/false).absolute_path;
    }
};

}  // namespace

TEST_CASE("an ask by the tool's rule names it, with the stages no allow pattern won",
          "[tool_executor][ask_cause]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy policy;
    AddPatterns(policy, "bash", {{"git *", PermissionMode::AlwaysAllow}}, PermissionMode::Ask);
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const nlohmann::json input = {{"command", "git status && make -j8"},
                                  {"stages", {"git status", "make -j8"}}};
    CHECK_FALSE(executor.Run("t1", "bash", input, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    const auto& request = checker.seen[0];
    REQUIRE(request.ask_causes.size() == 1);
    CHECK(request.ask_causes[0].kind == Kind::Rule);
    CHECK(request.ask_causes[0].unallowed_stages == std::vector<std::string>{"make -j8"});
    CHECK_FALSE(request.ask_causes[0].path.has_value());
    // Resolved as the causes' paths are (the temp dir is a symlink on macOS).
    CHECK(request.project_root == std::filesystem::weakly_canonical(ctx.project_root));
    // The operator's text is still there, beside the structure.
    CHECK(request.reason.find("no allow pattern matches `make -j8`") != std::string::npos);
}

TEST_CASE("an ask for a path outside the project names it and the tool's direction",
          "[tool_executor][ask_cause]") {
    OutsideLayout layout;
    Fixture f;
    f.AddTool("read").set_path_key("path");
    f.AddTool("write").set_path_key("path");
    UnreachablePermissionChecker checker;

    tools::PermissionPolicy policy = Rules(
        {{"read", PermissionMode::AlwaysAllow}, {"write", PermissionMode::AlwaysAllow}});
    policy.tools["read"].reads_only = true;
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(layout.root);
    const nlohmann::json input = {{"path", layout.outside.string()}};

    const auto read = executor.Explain(*f.registry.Find("read"), input, ctx);
    REQUIRE(read.mode == PermissionMode::Ask);
    REQUIRE(read.ask_causes.size() == 1);
    CHECK(read.ask_causes[0].kind == Kind::OutsideRead);
    CHECK(read.ask_causes[0].path == layout.placed());

    const auto write = executor.Explain(*f.registry.Find("write"), input, ctx);
    REQUIRE(write.ask_causes.size() == 1);
    CHECK(write.ask_causes[0].kind == Kind::OutsideWrite);
    CHECK(write.ask_causes[0].path == layout.placed());

    // Inside the project nothing asks, so nothing is named.
    const auto inside = executor.Explain(*f.registry.Find("write"), {{"path", "src/a.cpp"}}, ctx);
    CHECK(inside.mode == PermissionMode::AlwaysAllow);
    CHECK(inside.ask_causes.empty());
}

TEST_CASE("every step that asks is named, not only the last",
          "[tool_executor][ask_cause]") {
    OutsideLayout layout;
    Fixture f;
    f.AddTool("write").set_path_key("path");
    UnreachablePermissionChecker checker;

    // The tool's own rule asks, and so does the outside fold.
    const tools::PermissionPolicy policy = Rules({{"write", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(layout.root);

    const auto verdict =
        executor.Explain(*f.registry.Find("write"), {{"path", layout.outside.string()}}, ctx);
    REQUIRE(verdict.ask_causes.size() == 2);
    CHECK(verdict.ask_causes[0].kind == Kind::Rule);
    CHECK(verdict.ask_causes[1].kind == Kind::OutsideWrite);
}

TEST_CASE("an ask for a file the call writes or reads names it, placed or computed",
          "[tool_executor][ask_cause]") {
    OutsideLayout layout;
    Fixture f;
    auto owned = std::make_unique<FileNamingTool>();
    FileNamingTool* shell = owned.get();
    f.registry.Register(std::move(owned));
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy = Rules({{"shell", PermissionMode::AlwaysAllow},
                                                  {"shell_redirect", PermissionMode::AlwaysAllow},
                                                  {"shell_read", PermissionMode::AlwaysAllow}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context(layout.root);

    SECTION("a placed write outside") {
        const auto verdict = executor.Explain(
            *shell, {{"command", "x"}, {"writes", {layout.outside.string()}}}, ctx);
        REQUIRE(verdict.ask_causes.size() == 1);
        CHECK(verdict.ask_causes[0].kind == Kind::FileWrite);
        CHECK(verdict.ask_causes[0].path == layout.placed());
    }
    SECTION("a write whose path the shell computes") {
        const auto verdict =
            executor.Explain(*shell, {{"command", "x"}, {"computed_write", true}}, ctx);
        REQUIRE(verdict.ask_causes.size() == 1);
        CHECK(verdict.ask_causes[0].kind == Kind::FileWrite);
        CHECK_FALSE(verdict.ask_causes[0].path.has_value());
    }
    SECTION("a placed read outside") {
        const auto verdict = executor.Explain(
            *shell, {{"command", "x"}, {"reads", {layout.outside.string()}}}, ctx);
        REQUIRE(verdict.ask_causes.size() == 1);
        CHECK(verdict.ask_causes[0].kind == Kind::FileRead);
        CHECK(verdict.ask_causes[0].path == layout.placed());
    }
    SECTION("a write and a read, both named") {
        const auto verdict = executor.Explain(*shell,
                                              {{"command", "x"},
                                               {"writes", {layout.outside.string()}},
                                               {"reads", {layout.outside.string()}}},
                                              ctx);
        REQUIRE(verdict.ask_causes.size() == 2);
        CHECK(verdict.ask_causes[0].kind == Kind::FileWrite);
        CHECK(verdict.ask_causes[1].kind == Kind::FileRead);
    }
    SECTION("files inside the project ask nothing") {
        const auto verdict =
            executor.Explain(*shell, {{"command", "x"}, {"writes", {"out.txt"}}}, ctx);
        CHECK(verdict.mode == PermissionMode::AlwaysAllow);
        CHECK(verdict.ask_causes.empty());
    }
}

TEST_CASE("an ask by a plugin permission model names the model",
          "[tool_executor][ask_cause]") {
    Fixture f;
    f.AddTool("mcp__search__query");
    AlwaysAllowPermissionChecker checker;

    mcp::McpPermissionPolicy mcp;
    mcp.default_mode = PermissionMode::Ask;
    tools::ToolExecutor executor(f.registry, checker, {},
                                 tools::PermissionModels{mcp::BindMcpPermissionModel(mcp)},
                                 PermissionRunMode::Normal);
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "mcp__search__query", nlohmann::json::object(), ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    REQUIRE(checker.seen[0].ask_causes.size() == 1);
    CHECK(checker.seen[0].ask_causes[0].kind == Kind::Model);
}

TEST_CASE("an ask by the tool's own narrowing names the tool",
          "[tool_executor][ask_cause]") {
    Fixture f;
    f.registry.Register(std::make_unique<NarrowingTool>());
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy policy = Rules({{"skill", PermissionMode::AlwaysAllow}});
    tools::ToolExecutor executor(f.registry, checker, policy, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const auto verdict = executor.Explain(*f.registry.Find("skill"), nlohmann::json::object(), ctx);
    REQUIRE(verdict.mode == PermissionMode::Ask);
    REQUIRE(verdict.ask_causes.size() == 1);
    CHECK(verdict.ask_causes[0].kind == Kind::Tool);
}

TEST_CASE("a verdict that does not ask names no cause", "[tool_executor][ask_cause]") {
    OutsideLayout layout;
    Fixture f;
    f.AddTool("write").set_path_key("path");
    UnreachablePermissionChecker checker;
    auto ctx = f.Context(layout.root);
    const nlohmann::json input = {{"path", layout.outside.string()}};

    // The outside fold asks; a deny later in the fold, or a run mode, settles it.
    const tools::PermissionPolicy asks = Rules({{"write", PermissionMode::AlwaysAllow}});
    for (const auto run_mode : {PermissionRunMode::Bypass, PermissionRunMode::AllowOnly}) {
        tools::ToolExecutor executor(f.registry, checker, asks, {}, run_mode);
        const auto verdict = executor.Explain(*f.registry.Find("write"), input, ctx);
        CHECK(verdict.mode != PermissionMode::Ask);
        CHECK(verdict.ask_causes.empty());
    }
    const tools::PermissionPolicy denies =
        Rules({{"write", PermissionMode::AlwaysAllow}}, PermissionMode::AlwaysDeny);
    tools::ToolExecutor executor(f.registry, checker, denies, {}, PermissionRunMode::Normal);
    CHECK(executor.Explain(*f.registry.Find("write"), input, ctx).ask_causes.empty());
}

TEST_CASE("a non-tool subject's ask names its owner's default as the rule",
          "[tool_executor][ask_cause]") {
    Fixture f;
    AlwaysAllowPermissionChecker checker;
    tools::ToolExecutor executor(f.registry, checker, {}, {}, PermissionRunMode::Normal);
    auto ctx = f.Context();

    const tools::SubjectCheck check{"signals", {.kind = "signal", .key = "deploy"}, "a signal",
                                    PermissionMode::Ask};
    CHECK(executor.CheckSubject(check, ctx).allowed);
    REQUIRE(checker.seen.size() == 1);
    REQUIRE(checker.seen[0].ask_causes.size() == 1);
    // No model of the owner's answered: its default decided.
    CHECK(checker.seen[0].ask_causes[0].kind == Kind::Rule);
    CHECK(checker.seen[0].project_root == std::filesystem::weakly_canonical(ctx.project_root));
}
