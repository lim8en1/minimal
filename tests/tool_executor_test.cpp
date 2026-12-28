#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <filesystem>
#include <fstream>
#include <memory>

#include "fakes.hpp"
#include "log_capture.hpp"
#include "minimal/mcp/naming.hpp"
#include "minimal/tools/tool_executor.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/mcp/mcp_permission_model.hpp"
#include "temp_dir.hpp"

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

TEST_CASE("Bypass cannot loosen a parent ceiling's deny", "[tool_executor][run_mode][ceiling]") {
    Fixture f;
    f.AddTool("bash");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy ceiling = Rules({{"bash", PermissionMode::AlwaysDeny}});

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Bypass, {ceiling});
    auto ctx = f.Context();

    CHECK(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);
    CHECK(f.tool->calls.empty());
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

// --- subagent ceilings --------------------------------------------------------
//
// A child session may never be more permissive than its parent. The parent's
// policies arrive as ceilings folded in via most_restrictive() -- remove that
// fold and every test in this block fails.

TEST_CASE("a policy ceiling tightens an otherwise-allowed tool",
          "[tool_executor][ceiling]") {
    Fixture f;
    f.AddTool("bash");
    GrantingPermissionChecker checker;

    // Child preset allows bash outright; the parent's Ask rule is the ceiling.
    const tools::PermissionPolicy ceiling = Rules({{"bash", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, AllowAllPolicy(f.registry), {},
                                 PermissionRunMode::Normal, {ceiling});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);

    CHECK(checker.seen.size() == 1);  // the ceiling forced the prompt
}

TEST_CASE("a ceiling with no rule for a tool caps the child at ask",
          "[tool_executor][ceiling]") {
    // A tool the parent's rules never mention ASKS at the parent, so a child
    // preset's `bash: allow` cannot run it unprompted: the absence of a rule
    // is a ceiling too, not a hole.
    Fixture f;
    f.AddTool("bash");
    GrantingPermissionChecker checker;

    const tools::PermissionPolicy child = Rules({{"bash", PermissionMode::AlwaysAllow}});
    const tools::PermissionPolicy ceiling = Rules({{"read", PermissionMode::AlwaysAllow}});

    tools::ToolExecutor executor(f.registry, checker, child, {}, PermissionRunMode::Normal,
                                 {ceiling});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);

    CHECK(checker.seen.size() == 1);
}

TEST_CASE("a ceiling can only tighten, never loosen", "[tool_executor][ceiling]") {
    // Invariant direction check: a permissive ceiling over a restrictive child
    // policy changes nothing. If the fold were a substitution this would run
    // unprompted.
    Fixture f;
    f.AddTool("bash");
    GrantingPermissionChecker checker;

    const tools::PermissionPolicy child = Rules({{"bash", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, child, {}, PermissionRunMode::Normal,
                                 {AllowAllPolicy(f.registry)});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", nlohmann::json::object(), ctx).is_error);

    CHECK(checker.seen.size() == 1);
}

TEST_CASE("the ceiling chain binds a grandchild by every ancestor, not its parent alone",
          "[tool_executor][ceiling][chain]") {
    // The grandparent denies bash; the parent -- itself bound by that deny --
    // allows it in its own rules. Handing the grandchild only its parent's
    // rules let it run bash: the grandchild escaped its grandparent. The chain
    // is root first, and every link folds.
    Fixture f;
    auto& bash = f.AddTool("bash");
    GrantingPermissionChecker checker;

    const tools::PermissionPolicy grandparent = Rules({{"bash", PermissionMode::AlwaysDeny}});
    const tools::PermissionPolicy parent = Rules({{"bash", PermissionMode::AlwaysAllow}});
    const tools::PermissionPolicy grandchild = Rules({{"bash", PermissionMode::AlwaysAllow}});

    tools::ToolExecutor executor(f.registry, checker, grandchild, {}, PermissionRunMode::Normal,
                                 {grandparent, parent});
    auto ctx = f.Context();
    const auto result = executor.Run("tu1", "bash", nlohmann::json::object(), ctx);
    CHECK(result.is_error);
    CHECK(bash.calls.empty());
    CHECK(checker.seen.empty());  // denied outright: nothing to ask
    // The reason names whose rule it was: not the parent's.
    const auto verdict = executor.Explain("bash", nlohmann::json::object(), ctx);
    REQUIRE(verdict.has_value());
    CHECK(verdict->mode == PermissionMode::AlwaysDeny);
    CHECK(verdict->reason.rfind("ancestor session: ", 0) == 0);
    CHECK(executor.policy_ceilings().size() == 2);
}

TEST_CASE("a ceiling's out_of_workdir rule governs a child's outside-path call",
          "[tool_executor][ceiling][out_of_workdir]") {
    // The outside rule is separate from the call rule, so the ceiling's
    // mode_for() never consults it: without the explicit fold a child preset
    // with out_of_workdir=allow would exceed its parent on exactly that axis.
    Fixture f;
    auto& tool = f.AddTool("write");
    tool.set_path_key("path");
    UnreachablePermissionChecker checker;

    const tools::PermissionPolicy child = AllowAllPolicy(f.registry);
    const tools::PermissionPolicy ceiling =
        Rules({{"write", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysDeny);

    tools::ToolExecutor executor(f.registry, checker, child, {}, PermissionRunMode::Normal,
                                 {ceiling});
    auto ctx = f.Context();

    const auto outside = executor.Run("tu1", "write", {{"path", "/etc/hosts"}}, ctx);
    CHECK(outside.is_error);
    CHECK(f.tool->calls.empty());

    // Inside the root the outside rule does not apply: the same call on a
    // workdir path still runs.
    const auto inside = executor.Run("tu2", "write", {{"path", "local.txt"}}, ctx);
    CHECK_FALSE(inside.is_error);
    CHECK(f.tool->calls.size() == 1);
}

TEST_CASE("an mcp ceiling governs mcp tools, not the policy ceiling",
          "[tool_executor][ceiling][mcp]") {
    Fixture f;
    f.AddTool("mcp__search__query");
    GrantingPermissionChecker checker;

    mcp::McpPermissionPolicy mcp;
    mcp.default_mode = PermissionMode::AlwaysAllow;  // the child would run it freely

    mcp::McpPermissionPolicy mcp_ceiling;
    mcp_ceiling.default_mode = PermissionMode::Ask;  // the parent asked first

    tools::ToolExecutor executor(
        f.registry, checker, AllowAllPolicy(f.registry),
        tools::PermissionModels{mcp::BindMcpPermissionModel(mcp)}, PermissionRunMode::Normal,
        {AllowAllPolicy(f.registry)}, {tools::PermissionModels{mcp::BindMcpPermissionModel(mcp_ceiling)}});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "mcp__search__query", nlohmann::json::object(), ctx).is_error);

    CHECK(checker.seen.size() == 1);
}

TEST_CASE("seeded grants silence prompts the parent already answered",
          "[tool_executor][grants]") {
    // Copy-at-spawn: re-prompting for every binary the parent's operator
    // approved would make subagents unusable.
    Fixture f;
    auto& tool = f.AddTool("bash");
    tool.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal, {}, {},
                                 {"bash:/usr/bin/git"});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("tu1", "bash", {{"command", "git status"}}, ctx).is_error);

    CHECK(checker.seen.empty());  // never asked
    CHECK(executor.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});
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

TEST_CASE("an aliased tool still hits the ceiling's per-tool deny",
          "[tool_executor][ceiling][invariant]") {
    // THE PERMISSION-KEY RULE, second enforcement point. The ceiling is the
    // PARENT's policy, whose rules are keyed by permission key --
    // so matching the ceiling on the SURFACE name missed every aliased tool,
    // and the child ran exactly the tool the parent's operator had denied,
    // under its alias. The lookup must go through PermissionKeyFor() like the
    // base policy's.
    Fixture f;
    f.registry.SetAttribution("tools-x");
    f.AddTool("bash");
    f.registry.ClearAttribution();
    f.registry.ApplyAliases({{"tools-x.bash", "ssh_bash"}});
    REQUIRE(f.registry.Find("ssh_bash") != nullptr);
    f.registry.SetPermissionKeys({{"ssh_bash", "bash"}});

    UnreachablePermissionChecker checker;

    // The child would run it freely; the parent denied it.
    const tools::PermissionPolicy child = Rules({{"bash", PermissionMode::AlwaysAllow}});
    const tools::PermissionPolicy ceiling = Rules({{"bash", PermissionMode::AlwaysDeny}});

    tools::ToolExecutor executor(f.registry, checker, child, {}, PermissionRunMode::Normal,
                                 {ceiling});
    auto ctx = f.Context();
    const auto block = executor.Run("tu1", "ssh_bash", nlohmann::json::object(), ctx);
    CHECK(block.is_error);           // denied outright: the ceiling's deny is the answer
    CHECK(f.tool->calls.empty());    // never executed
    CHECK_FALSE(checker.called);     // never even consulted
}

// --- a throwing tool must still answer its call ------------------------------------------

namespace {

// Throws from whichever plugin entry point the test selects. All three are
// reachable with input the MODEL wrote, and all three used to escape Run().
class ThrowingTool : public tools::Tool {
public:
    enum class Where { Execute, RuleKeyFor, Disclose };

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

    std::optional<std::string> rule_key_for(const nlohmann::json&) const override {
        if (where_ == Where::RuleKeyFor) throw std::runtime_error("kaboom");
        return std::nullopt;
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
    const auto where = GENERATE(ThrowingTool::Where::Execute, ThrowingTool::Where::RuleKeyFor,
                                ThrowingTool::Where::Disclose);

    tools::ToolRegistry registry;
    registry.Register(std::make_unique<ThrowingTool>(where));

    AlwaysAllowPermissionChecker checker;
    // Ask reaches rule_key_for AND Disclose.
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

TEST_CASE("the ceiling's out_of_workdir patterns match the canonical path for a pattern-free child",
          "[tool_executor][patterns][invariant]") {
    // Parent and child fold their outside rules the same way: the parent's
    // out_of_workdir patterns match the canonical absolute path, whether or
    // not the child's own policy carries any pattern rules.
    testing::TempDir dir;
    std::filesystem::create_directories(dir.path() / "builds" / "a");
    std::ofstream(dir.path() / "builds" / "a" / "out.txt") << "x";
    std::ofstream(dir.path() / "builds" / "other.txt") << "x";
    const auto base = std::filesystem::canonical(dir.path());
    std::filesystem::create_directories(base / "root");

    Fixture f;
    auto& read = f.AddTool("read");
    read.set_path_key("path");
    AlwaysAllowPermissionChecker checker;

    const tools::PermissionPolicy child_policy = AllowAllPolicy(f.registry);  // no patterns
    tools::PermissionPolicy ceiling = AllowAllPolicy(f.registry);
    ceiling.tools["read"].outside->patterns.push_back(
        {(base / "builds" / "a" / "**").string(), PermissionMode::AlwaysDeny});

    tools::ToolExecutor executor(f.registry, checker, child_policy, {},
                                 PermissionRunMode::Normal, {ceiling});
    auto ctx = f.Context(base / "root");

    const auto denied =
        executor.Run("t1", "read", {{"path", (base / "builds" / "a" / "out.txt").string()}}, ctx);
    CHECK(denied.is_error);
    CHECK(TextOf(denied).find("parent session, outside the project: pattern") !=
          std::string::npos);
    CHECK_FALSE(
        executor.Run("t2", "read", {{"path", (base / "builds" / "other.txt").string()}}, ctx)
            .is_error);
    CHECK(checker.seen.empty());
}

TEST_CASE("the ceiling's patterns tighten a child's pattern-allow",
          "[tool_executor][patterns][invariant]") {
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    tools::PermissionPolicy child_policy;  // the child's own allow
    AddPatterns(child_policy, "bash", {{"git *", PermissionMode::AlwaysAllow}});
    tools::PermissionPolicy ceiling;       // the parent's ask for the same commands
    AddPatterns(ceiling, "bash", {{"git *", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, child_policy, {},
                                 PermissionRunMode::Normal, {ceiling});
    auto ctx = f.Context();

    // Child pattern says allow; ceiling pattern says ask; the fold keeps ask.
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
}

TEST_CASE("the ceiling's patterns match even when the child's own policy has none",
          "[tool_executor][patterns][invariant]") {
    // The regression: the pattern subject was computed only when the CHILD's
    // policy carried pattern rules, so a pattern-free child preset silenced
    // the parent's {"git *": "ask"} ceiling entirely -- exactly the common
    // configuration, since most child presets declare no patterns at all.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    AlwaysAllowPermissionChecker checker;

    const tools::PermissionPolicy child_policy = AllowAllPolicy(f.registry);  // no patterns at all
    // The ceiling's own mode is permissive too, so the ceiling's PATTERN is
    // the only thing that can force the prompt below.
    tools::PermissionPolicy ceiling = AllowAllPolicy(f.registry);
    AddPatterns(ceiling, "bash", {{"git *", PermissionMode::Ask}});

    tools::ToolExecutor executor(f.registry, checker, child_policy, {},
                                 PermissionRunMode::Normal, {ceiling});
    auto ctx = f.Context();

    // The ceiling's pattern alone must force the prompt on a matching command...
    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    REQUIRE(checker.seen.size() == 1);
    // ...and a non-matching command stays allowed on both sides.
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "ls -la"}}, ctx).is_error);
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
    CHECK(checker.seen.size() == 2);    // ...but never a pattern ask
}

TEST_CASE("a ceiling's ask pattern is not satisfied by seeded grants",
          "[tool_executor][patterns][grants][invariant]") {
    // A child inherits the parent's grants AND the parent's policy as its
    // ceiling; the inherited grant must not answer the parent's ask pattern.
    Fixture f;
    auto& bash = f.AddTool("bash");
    bash.set_command_subject(true);
    bash.set_disclosure(Disclosing({"bash:/usr/bin/git"}));
    GrantingPermissionChecker checker;

    tools::PermissionPolicy ceiling = AskBashPolicy();
    AddPatterns(ceiling, "bash", {{"git push *", PermissionMode::Ask}});
    tools::ToolExecutor executor(f.registry, checker, AskBashPolicy(), {},
                                 PermissionRunMode::Normal, {ceiling}, {},
                                 {"bash:/usr/bin/git"});
    auto ctx = f.Context();

    CHECK_FALSE(executor.Run("t1", "bash", {{"command", "git status"}}, ctx).is_error);
    CHECK(checker.seen.empty());
    CHECK_FALSE(executor.Run("t2", "bash", {{"command", "git push origin"}}, ctx).is_error);
    CHECK(checker.seen.size() == 1);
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
    tools::ToolExecutor executor(f.registry, checker, build, {}, PermissionRunMode::Normal,
                                 {}, {}, {"bash:/usr/bin/git"});
    auto ctx = f.Context();
    CHECK_FALSE(executor.Run("t1", "write", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 1);

    executor.SetPolicies(Rules({{"write", PermissionMode::AlwaysDeny}}), {});
    CHECK(executor.Run("t2", "write", nlohmann::json::object(), ctx).is_error);
    CHECK(checker.seen.size() == 1);  // denied by policy, never prompted
    // Grants are the session's, not the preset's: they survive the swap.
    CHECK(executor.granted_keys() == std::vector<std::string>{"bash:/usr/bin/git"});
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

TEST_CASE("Explain names folds, ceilings and run modes", "[tool_executor][explain]") {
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

    const tools::PermissionPolicy parent =
        Rules({{"read", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysDeny);
    const tools::PermissionPolicy child =
        Rules({{"read", PermissionMode::AlwaysAllow}}, /*outside=*/PermissionMode::AlwaysAllow);
    tools::ToolExecutor sub(f.registry, checker, child, {}, PermissionRunMode::Normal, {parent});
    const auto capped = sub.Explain(read, outside, ctx);
    CHECK(capped.mode == PermissionMode::AlwaysDeny);
    CHECK(capped.reason ==
          "parent session, outside the project: test: read outside the project=deny");
    CHECK(capped.model_reason ==
          "parent session, outside the project: a rule denies `read` outside the project");
}
