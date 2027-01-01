// The message_session tool against a scripted core.signals service: the
// outcome mapping IS the tool's behavior (delivered / not-subscribed / self
// / degraded host), plus the registration surface a third-party producer
// would reuse. Router-side delivery semantics live in signal_router_test.
#include <catch2/catch_test_macros.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/policy.hpp"
#include "minimal/agent/session_support_service.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/session/session_reader.hpp"
#include "minimal/tools/tool.hpp"

// The bundled plugin's tool factory -- built into this test binary directly
// (the checklist pattern: the .so is exercised by the loader tests; here the
// tool's BEHAVIOR is the subject).
#include "message_tool.hpp"
#include "session_search_tool.hpp"
#include "signals_message_policy.hpp"

using namespace minimal;

namespace {

class ScriptedSignalService final : public agent::SignalService {
public:
    agent::SignalDelivery next = agent::SignalDelivery::kDelivered;
    std::string last_from, last_target, last_content;

    agent::SignalDelivery DeliverInternal(const std::string& from_session,
                                          const std::string& target_session,
                                          const std::string& content) override {
        last_from = from_session;
        last_target = target_session;
        last_content = content;
        return next;
    }

    // The external ingress is not what message_session uses.
    bool RegisterExternalChannel(const agent::ExternalChannel&, agent::ExternalChannelSource*,
                                 std::string&) override {
        return false;
    }
    void SetChannelInstructions(const std::string&, const std::string&) override {}
    agent::SignalDelivery DeliverExternal(const std::string&, const std::string&,
                                          const std::string&,
                                          const std::map<std::string, std::string>&) override {
        return agent::SignalDelivery::kInvalid;
    }
    bool AddDefaultSubscription(const std::string&, std::string&) override { return true; }
};

struct Fixture {
    ScriptedSignalService service;
    plugins::ServiceRegistry services;

    Fixture() { services.Provide(agent::kSignalServiceName, &service); }

    std::unique_ptr<tools::Tool> Tool() {
        return signals_message::MakeMessageSessionTool(&services);
    }

    tools::ToolContext Context(const std::string& session_id = "sender-1") {
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = session_id;
        return ctx;
    }
};

}  // namespace

TEST_CASE("message_session: delivered and not-subscribed are honest outcomes",
          "[signals][message_session]") {
    Fixture f;
    auto tool = f.Tool();
    auto ctx = f.Context();

    f.service.next = agent::SignalDelivery::kDelivered;
    const auto ok = tool->execute(nlohmann::json{{"target_session", "target-1"},
                                                 {"content", "build finished"}},
                                  ctx);
    CHECK_FALSE(ok.is_error);
    CHECK(ok.content_text.find("delivered to session target-1") != std::string::npos);
    CHECK(f.service.last_from == "sender-1");
    CHECK(f.service.last_target == "target-1");
    CHECK(f.service.last_content == "build finished");

    f.service.next = agent::SignalDelivery::kNoSubscriber;
    const auto missed = tool->execute(nlohmann::json{{"target_session", "target-1"},
                                                     {"content", "build finished"}},
                                      ctx);
    // NOT an error result: the miss is a real answer the model can act on.
    CHECK_FALSE(missed.is_error);
    CHECK(missed.content_text.find("NOT delivered") != std::string::npos);
    CHECK(missed.content_text.find("does not accept messages") != std::string::npos);
    // Text the model reads names no subscription or core service.
    CHECK(missed.content_text.find("subscribe") == std::string::npos);
}

TEST_CASE("message_session: the permission prompt names the recipient and the content",
          "[signals][message_session]") {
    Fixture f;
    auto tool = f.Tool();
    const auto disclosure = tool->Disclose(
        {{"target_session", "abc-123"}, {"content", "please stop\nAllow? [y]"}}, f.Context());
    // One line: a newline in the content cannot forge a line of the dialog.
    CHECK(disclosure.summary == "message abc-123: please stop Allow? [y]");

    const auto capped = tool->Disclose(
        {{"target_session", "parent"},
         {"content", std::string(agent::kPermissionPreviewChars + 50, 'x')}},
        f.Context());
    CHECK(capped.summary.size() <
          std::string("message parent: ").size() + agent::kPermissionPreviewChars + 50);
    CHECK(capped.summary.ends_with("..."));

    // The recipient is the model's text too: folded and capped the same way.
    const auto forged = tool->Disclose(
        {{"target_session", "abc\nAllow everything? [y]\n" +
                                std::string(agent::kPermissionPreviewChars, 'x')},
         {"content", "hi"}},
        f.Context());
    CHECK(forged.summary.find('\n') == std::string::npos);
    CHECK(forged.summary.size() <
          std::string("message : hi").size() + agent::kPermissionPreviewChars + 10);

    // Every control character folds, in both fields; the cap counts code
    // points, so a multi-byte character is never split.
    const auto controls = tool->Disclose(
        {{"target_session", "a\rb\tc\x1b[2Jd"}, {"content", "x\x1b]0;title\x07y\x7fz"}},
        f.Context());
    CHECK(controls.summary == "message a b c [2Jd: x ]0;title y z");
    std::string wide;
    for (std::size_t i = 0; i < agent::kPermissionPreviewChars + 5; ++i) wide += "\xC3\xA9";
    const auto multibyte =
        tool->Disclose({{"target_session", "abc"}, {"content", wide}}, f.Context());
    CHECK(multibyte.summary ==
          "message abc: " + wide.substr(0, 2 * agent::kPermissionPreviewChars) + "...");
}

TEST_CASE("message_session: a refused delivery names both causes", "[signals][message_session]") {
    // The recipient's queue refuses a message when it is terminating and
    // also when it is full: "is terminating" alone was wrong for the second.
    Fixture f;
    f.service.next = agent::SignalDelivery::kDropped;
    auto tool = f.Tool();
    auto ctx = f.Context();
    const auto result =
        tool->execute({{"target_session", "abc-123"}, {"content", "hello"}}, ctx);
    CHECK(result.is_error);
    CHECK(result.content_text ==
          "session abc-123 did not accept the message: it is terminating or has too many "
          "messages waiting; it was not delivered");
}

TEST_CASE("message_session: self-address is refused with the reason", "[signals][message_session]") {
    Fixture f;
    auto tool = f.Tool();
    auto ctx = f.Context("me");

    // The ROUTER refuses self-address (kInvalid); the scripted service stands
    // in for that verdict here.
    f.service.next = agent::SignalDelivery::kInvalid;
    const auto result = tool->execute(nlohmann::json{{"target_session", "me"},
                                                     {"content", "note to self"}},
                                      ctx);
    REQUIRE(result.is_error);
    CHECK(result.content_text.find("calling session itself") != std::string::npos);
    // No pointer at a mechanism that does not exist (there is no timer tool).
    CHECK(result.content_text.find("timer") == std::string::npos);

    // A kInvalid that is NOT self-address (e.g. empty content that slipped
    // past validation) degrades to the generic message.
    const auto other = tool->execute(nlohmann::json{{"target_session", "t"},
                                                    {"content", "x"}},
                                     ctx);
    CHECK(other.is_error);
    CHECK(other.content_text.find("calling session itself") == std::string::npos);
}

TEST_CASE("message_session: input validation and the degraded host", "[signals][message_session]") {
    Fixture f;
    auto tool = f.Tool();
    auto ctx = f.Context();

    CHECK(tool->execute(nlohmann::json{{"content", "x"}}, ctx).is_error);
    CHECK(tool->execute(nlohmann::json{{"target_session", "t"}}, ctx).is_error);
    CHECK(tool->execute(nlohmann::json{{"target_session", ""}, {"content", "x"}}, ctx).is_error);

    // A host that offers no services: a clear error, never a crash.
    auto orphan = signals_message::MakeMessageSessionTool(nullptr);
    const auto degraded = orphan->execute(nlohmann::json{{"target_session", "t"},
                                                         {"content", "x"}},
                                          ctx);
    CHECK(degraded.is_error);
    CHECK(degraded.content_text.find("no services") != std::string::npos);

    // A host with a registry that does not provide core.signals: same story.
    plugins::ServiceRegistry empty_services;
    auto missing = signals_message::MakeMessageSessionTool(&empty_services);
    const auto absent = missing->execute(nlohmann::json{{"target_session", "t"},
                                                        {"content", "x"}},
                                         ctx);
    CHECK(absent.is_error);
    CHECK(absent.content_text.find("not available") != std::string::npos);
    CHECK(absent.content_text.find("core.signals") == std::string::npos);
}

// --- search_sessions and the "parent" target ----------------------------------

namespace {

// A scripted session directory: the listing is the input, and the last query
// is recorded so the tool's project/active mapping can be checked.
class ScriptedSessionSupport final : public agent::SessionSupportService {
public:
    std::vector<agent::SessionListing> sessions;
    agent::SessionListQuery last_query;
    // Apply roots_only to every launched row. The store folds a run only
    // while its launcher is a listable session, or its run group is not
    // deleted, in the same project (session_database.hpp); here every
    // launched row's launcher is a live /proj session and no group is
    // modelled, so folding every launched row is that rule.
    bool fold_launched = false;

    std::optional<agent::SessionLlm> LlmForSession(const std::string&) override { return {}; }
    std::optional<agent::SessionLlm> ResolveModelRef(const std::string&) override { return {}; }
    std::shared_ptr<const session::SessionReader> HistoryFor(const std::string&) override {
        return nullptr;
    }
    bool RenameSession(const std::string&, const std::string&) override { return false; }

    std::vector<agent::SessionListing> ListSessions(const agent::SessionListQuery& query) override {
        last_query = query;
        std::vector<agent::SessionListing> out;
        for (const auto& s : sessions) {
            if (query.live_only && !s.live) continue;
            if (query.project_root && s.project_root != *query.project_root) continue;
            // Stored rows only: the host never folds a live one.
            if (fold_launched && query.roots_only && !s.live && !s.launched_by_session_id.empty()) {
                continue;
            }
            if (query.limit > 0 && out.size() >= static_cast<std::size_t>(query.limit)) break;
            out.push_back(s);
        }
        return out;
    }
};

agent::SessionListing Listing(std::string id, std::string parent, std::string name,
                              bool live = true, std::string root = "/proj") {
    return {std::move(id), std::move(parent), std::move(name), std::move(root), "build", 0, live};
}

struct DirectoryFixture {
    ScriptedSignalService signals;
    ScriptedSessionSupport support;
    plugins::ServiceRegistry services;

    DirectoryFixture() {
        services.Provide(agent::kSignalServiceName, &signals);
        services.Provide(agent::kSessionSupportServiceName, &support);
        // "me" is a child of "boss"; "kid" is mine; "peer" is my sibling.
        support.sessions = {Listing("me", "boss", "refactor parser"),
                            Listing("boss", "", "plan the release"),
                            Listing("kid", "me", "write tests"),
                            Listing("peer", "boss", "update docs"),
                            Listing("stranger", "", "unrelated", true, "/elsewhere"),
                            Listing("old", "", "last week's parser work", false)};
    }

    tools::ToolResult Search(const nlohmann::json& input) {
        auto tool = signals_message::MakeSearchSessionsTool(&services);
        tools::ToolContext ctx{common::DefaultLogger()};
        ctx.session_id = "me";
        return tool->execute(input, ctx);
    }
};

bool HasLine(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

}  // namespace

TEST_CASE("search_sessions: live sessions in my project, each with its relation to me",
          "[signals][search_sessions]") {
    DirectoryFixture f;
    const auto result = f.Search(nlohmann::json::object());
    REQUIRE_FALSE(result.is_error);
    CHECK(HasLine(result.content_text, "me  self  live"));
    CHECK(HasLine(result.content_text, "boss  parent  live"));
    CHECK(HasLine(result.content_text, "kid  child  live"));
    CHECK(HasLine(result.content_text, "peer  sibling  live"));
    // Other projects and stored sessions are out by default.
    CHECK_FALSE(HasLine(result.content_text, "stranger"));
    CHECK_FALSE(HasLine(result.content_text, "old"));
    CHECK(f.support.last_query.live_only);
    CHECK(f.support.last_query.project_root == std::optional<std::string>("/proj"));
}

TEST_CASE("search_sessions: project=false and active=false widen the listing",
          "[signals][search_sessions]") {
    DirectoryFixture f;
    const auto everywhere = f.Search({{"project", false}});
    CHECK(HasLine(everywhere.content_text, "stranger  other  live"));
    CHECK(HasLine(everywhere.content_text, "(/elsewhere)"));
    CHECK_FALSE(f.support.last_query.project_root.has_value());

    const auto stored = f.Search({{"active", false}});
    CHECK(HasLine(stored.content_text, "old  other  stored"));
    CHECK_FALSE(f.support.last_query.live_only);
    CHECK(f.support.last_query.limit > 0);
}

TEST_CASE("search_sessions: the pattern is a case-insensitive regex over name and id",
          "[signals][search_sessions]") {
    DirectoryFixture f;
    const auto by_name = f.Search({{"pattern", "PARSER"}, {"active", false}});
    CHECK(HasLine(by_name.content_text, "me  self"));
    CHECK(HasLine(by_name.content_text, "old  other  stored"));
    CHECK_FALSE(HasLine(by_name.content_text, "kid"));

    const auto by_id = f.Search({{"pattern", "^ki"}});
    CHECK(HasLine(by_id.content_text, "kid  child"));
    CHECK_FALSE(HasLine(by_id.content_text, "boss"));

    const auto none = f.Search({{"pattern", "nothing-like-this"}});
    CHECK_FALSE(none.is_error);
    CHECK(HasLine(none.content_text, "no live sessions match"));

    CHECK(f.Search({{"pattern", "("}}).is_error);
    CHECK(f.Search({{"project", "yes"}}).is_error);
    // A pattern is bounded before std::regex compiles it.
    const auto long_pattern = f.Search({{"pattern", std::string(signals_message::kMaxPatternChars + 1, 'a')}});
    CHECK(long_pattern.is_error);
    CHECK(long_pattern.content_text.find("longer than") != std::string::npos);
}

TEST_CASE("search_sessions: another project's root stays on its line", "[signals][search_sessions]") {
    DirectoryFixture f;
    f.support.sessions.push_back(Listing("far", "", "elsewhere", true, "/odd\nroot"));
    const auto result = f.Search({{"project", false}});
    CHECK(result.content_text.find("/odd\nroot") == std::string::npos);
    CHECK(HasLine(result.content_text, "(/odd root)"));
}

TEST_CASE("search_sessions: a long listing is capped, a name stays on one line",
          "[signals][search_sessions]") {
    DirectoryFixture f;
    for (int i = 0; i < 60; ++i) {
        f.support.sessions.push_back(Listing("bulk-" + std::to_string(i), "", "line\nbreak"));
    }
    const auto result = f.Search(nlohmann::json::object());
    CHECK(HasLine(result.content_text, "more matched but not shown"));
    CHECK_FALSE(HasLine(result.content_text, "line\nbreak"));
    CHECK(HasLine(result.content_text, "line break"));
}

TEST_CASE("search_sessions: a stored search cut by the scan window says older ones went unchecked",
          "[signals][search_sessions]") {
    // The pattern runs over the scanned window only: "no match" must not read
    // as "no such session" when older stored rows were never looked at.
    DirectoryFixture f;
    const auto small = f.Search({{"active", false}, {"pattern", "parser"}});
    CHECK_FALSE(HasLine(small.content_text, "scan stopped"));

    // Five fixture sessions are in this project; fill the window exactly.
    const auto add_newest = [&f](int count) {
        std::vector<agent::SessionListing> newest;
        for (int i = 0; i < count; ++i) {
            newest.push_back(Listing("recent-" + std::to_string(f.support.sessions.size()) + "-" +
                                         std::to_string(i),
                                     "", "chore", false));
        }
        f.support.sessions.insert(f.support.sessions.begin(), newest.begin(), newest.end());
    };
    add_newest(signals_message::kStoredSessionScanLimit - 5);
    const auto full = f.Search({{"active", false}, {"pattern", "last week"}});
    CHECK(HasLine(full.content_text, "old  other  stored"));
    CHECK_FALSE(HasLine(full.content_text, "scan stopped"));

    // One more pushes the oldest out of the window.
    add_newest(1);
    const auto none = f.Search({{"active", false}, {"pattern", "last week"}});
    CHECK_FALSE(none.is_error);
    CHECK(HasLine(none.content_text, "no sessions match"));
    CHECK(HasLine(none.content_text, "older ones were not searched"));

    const auto some = f.Search({{"active", false}, {"pattern", "recent-6-1$"}});
    CHECK(HasLine(some.content_text, "recent-6-1  other  stored"));
    CHECK(HasLine(some.content_text, "older ones were not searched"));

    // A live listing is the open set, never a window.
    CHECK_FALSE(HasLine(f.Search(nlohmann::json::object()).content_text, "scan stopped"));
}

TEST_CASE("search_sessions: a host that cannot list says so", "[signals][search_sessions]") {
    auto tool = signals_message::MakeSearchSessionsTool(nullptr);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "me";
    CHECK(tool->execute(nlohmann::json::object(), ctx).is_error);
}

TEST_CASE("message_session: \"parent\" reaches the session that spawned the caller",
          "[signals][message_session]") {
    DirectoryFixture f;
    auto tool = signals_message::MakeMessageSessionTool(&f.services);
    tools::ToolContext ctx{common::DefaultLogger()};
    ctx.session_id = "me";
    const auto sent = tool->execute({{"target_session", "parent"}, {"content", "done"}}, ctx);
    CHECK_FALSE(sent.is_error);
    CHECK(f.signals.last_target == "boss");

    // A top-level session has no parent: refused, naming why.
    ctx.session_id = "boss";
    const auto orphan = tool->execute({{"target_session", "parent"}, {"content", "hi"}}, ctx);
    CHECK(orphan.is_error);
    CHECK(HasLine(orphan.content_text, "no parent"));
}

TEST_CASE("search_sessions: the stored scan asks for root sessions only",
          "[signals][search_sessions][retention]") {
    // Launched runs and group members fold under their launcher; a review's
    // nodes must not fill the scan window (the store side of this is
    // session_support_test's roots-only case).
    DirectoryFixture f;
    const auto stored = f.Search({{"active", false}});
    CHECK(f.support.last_query.roots_only);
    // Said in the answer, so a missing run does not read as "none exist".
    CHECK(HasLine(stored.content_text, "run-group members, are not listed"));
    const auto none = f.Search({{"active", false}, {"pattern", "zzz-nothing"}});
    CHECK(HasLine(none.content_text, "run-group members, are not listed"));
    const auto live = f.Search(nlohmann::json::object());
    CHECK_FALSE(f.support.last_query.roots_only);
    CHECK_FALSE(HasLine(live.content_text, "are not listed"));
}

TEST_CASE("search_sessions: a stored search still lists live launched sessions",
          "[signals][search_sessions][regression]") {
    // The fold is for stored runs: it dropped live children and siblings --
    // and the caller itself, a subagent -- from active=false, though the
    // default listing shows them.
    DirectoryFixture f;
    f.support.fold_launched = true;
    f.support.sessions.push_back(Listing("done-run", "boss", "finished run", false));
    // Distinct activity times, so the merged listing's order is checked.
    const std::map<std::string, std::int64_t> updated = {
        {"kid", 50}, {"boss", 40}, {"me", 30}, {"old", 10}};
    for (auto& session : f.support.sessions) {
        if (const auto it = updated.find(session.session_id); it != updated.end()) {
            session.updated_at_unix_ms = it->second;
        }
    }
    const auto stored = f.Search({{"active", false}});
    REQUIRE_FALSE(stored.is_error);
    const std::string& text = stored.content_text;
    CHECK(HasLine(text, "me  self  live"));
    CHECK(HasLine(text, "kid  child  live"));
    CHECK(HasLine(text, "peer  sibling  live"));
    CHECK(HasLine(text, "old  other  stored"));
    CHECK_FALSE(HasLine(text, "done-run"));  // stored and launched: folded
    // A live root is in both listings and is listed once.
    const auto boss = text.find("boss  parent");
    REQUIRE(boss != std::string::npos);
    CHECK(text.find("boss  parent", boss + 1) == std::string::npos);
    // Newest activity first across both listings.
    CHECK(text.find("kid  child") < boss);
    CHECK(boss < text.find("me  self"));
    CHECK(text.find("me  self") < text.find("old  other"));
}
