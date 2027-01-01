// End-to-end over a real gRPC channel on a unix socket -- the fourth test tier
#include <algorithm>
#include <set>
// in ARCHITECTURE.md, and the first tier this project has ever had. Everything
// below the provider is real: real service, real Session, real worker thread,
// real ToolExecutor, real permission round-trip.

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <regex>
#include <map>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

#include <future>
#include <stdexcept>
#include <grpcpp/create_channel.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/server_builder.h>

#include "deadline.hpp"
#include <functional>
#include "fakes.hpp"
#include "minimal/agent/round_gate.hpp"
#include "child_links.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "../../plugins/server/commands-core/core_commands.hpp"
#include "minimal/commands/replaceable_commands.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/rpc/stream_attachment.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/client/plugins/host_seams.hpp"
#include "log_capture.hpp"
#include "minimal/client/session_client.hpp"
#include "minimal/common/server_handover.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "minimal/rpc/catalog_watch.hpp"
#include "minimal/rpc/server.hpp"
#include "minimal/rpc/session_service.hpp"
#include "minimal/tools/permission.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/v1/session_service.grpc.pb.h"
#include "tools-fs/permission.hpp"

using namespace minimal;
using namespace std::chrono_literals;

namespace {

// Each session builds its own provider through the factory, so the script is
// shared and replayed per session rather than held by one instance.
//
// Every scripted response carries stream events. That is not decoration: with a
// silent response the server writes nothing, the client blocks in Read(), and
// the server blocks in Read() waiting for the client -- a test that hangs rather
// than fails. A real provider always streams.
struct ServiceFixture {
    ServiceFixture() {
        // A unique arena per process: catch_discover_tests runs every TEST_CASE
        // as its own ctest entry, so a fixed path would be wiped out from under
        // a concurrent run of this very file (ctest -j).
        // TempDir, not a temp_directory_path()/<long-name> arena: the unix
        // socket lives in here, and macOS caps sun_path at ~104 bytes -- a
        // readable-but-long arena name silently fails to bind.
        dir = tempdir.path();
        std::filesystem::create_directories(dir / "agents");
        std::filesystem::create_directories(dir / "work");

        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                              {"default_model", "main/test-model"}}.dump());
        Write("agents/main.md", "---\nname: main\nmodel: main/test-model\nplugins:\n"
                                "  tools-bash: {enabled_tools: [bash]}\n"
                                "  tools-fs: {enabled_tools: [read]}\n"
                                "  test: {enabled_tools: [manual_tool, auto_tool, gate]}\n---\n"
                                "You help.\n");

        // ONE SHARED SCRIPT, consumed in real time -- the same multi-session
        // determinism ScriptedProviderScript was built for. Provider instances
        // are SHARED across sessions by ProviderInstanceCache (they are
        // stateless by contract), so a fixture that handed each session its own
        // seeded copy would fight the design: resume and multi-session tests
        // would get a provider whose queue was already consumed. Pushing onto
        // the live script works for every session, whenever it is pushed.
        script = std::make_shared<testing::ScriptedProviderScript>();
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    void Script(llm::ChatResponse response, std::vector<llm::StreamEvent> events = {}) {
        if (events.empty()) {
            events = {llm::StreamEvent{llm::MessageStartEvent{"m-1", "test-model"}},
                      llm::StreamEvent{llm::MessageStopEvent{}}};
        }
        script->Push(std::move(response), std::move(events));
    }

    // Loads the advisor fixture through the REAL loader -- the first
    // service-level test to run PluginLoader, because a registration seam
    // proven only in-process proves nothing about symbol lookup or attribution.
    void LoadAdvisorPlugin() {
        plugins::PluginCandidate candidate;
        candidate.file = std::filesystem::path(MINIMAL_FIXTURE_DIR) / "fixture-advisor.so";
        candidate.provenance = plugins::Provenance::User;
        candidate.enabled = true;
        plugins::PluginLoader loader(plugins::HostRegistries{
            .tools = &tools, .providers = &providers, .permission_advisors = &permission_advisors});
        const auto records = loader.LoadAll({candidate});
        REQUIRE(records.size() == 1);
        REQUIRE(records.front().ok());
        REQUIRE(!records.front().Registered("advisor").empty());
    }

    // Same, with a config slice for plugins whose registration reads one
    // (the decision-advisor E2E: the loopback stub URL rides the plugin's own
    // config, exactly as a real plugins.d/decision-advisor.json would carry it).
    void LoadAdvisorPlugin(const nlohmann::json& config, const std::string& file) {
        plugins::PluginCandidate candidate;
        candidate.file = std::filesystem::path(MINIMAL_FIXTURE_DIR) / file;
        candidate.provenance = plugins::Provenance::User;
        candidate.enabled = true;
        candidate.config = config;
        plugins::PluginLoader loader(plugins::HostRegistries{
            .tools = &tools, .providers = &providers, .permission_advisors = &permission_advisors});
        const auto records = loader.LoadAll({candidate});
        REQUIRE(records.size() == 1);
        REQUIRE(records.front().ok());
        REQUIRE(!records.front().Registered("advisor").empty());
    }

    // Loads the generic-channel endpoint fixture through the REAL loader, so
    // PluginCall/PluginSubscribe dispatch runs against a dlopen'd PluginEndpoint.
    void LoadEndpointPlugin() {
        plugins::PluginCandidate candidate;
        candidate.file = std::filesystem::path(MINIMAL_FIXTURE_DIR) / "fixture-endpoint.so";
        candidate.provenance = plugins::Provenance::User;
        candidate.enabled = true;
        // The endpoint lands under the plugin's own name, which is what the
        // RPC dispatches by.
        plugins::PluginLoader loader(
            plugins::HostRegistries{.tools = &tools, .providers = &providers, .services = &services});
        const auto records = loader.LoadAll({candidate});
        REQUIRE(records.size() == 1);
        REQUIRE(records.front().ok());
        REQUIRE(records.front().Registered("service").size() == 1);
    }

    // Built after the script and any tools, so a session sees the finished setup.
    void Start() {
        catalog = std::make_unique<config::ProvidersConfig>(
            config::LoadProvidersConfig(dir / "providers.json"));
        presets = std::make_unique<agent::AgentPresetRegistry>(
            dir, config::LoadSettingsConfig(dir / "settings.json"), *catalog);
        presets->SetPermissionModels(&permission_models);
        auto script_copy = script;
        providers.Register("fake", [script_copy](const llm::ProviderConfig&) {
            return std::make_unique<testing::ScriptedProvider>(script_copy);
        });
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        db = std::make_unique<session::SessionDatabase>(dir / "sessions.db");
        sessions_commands = &commands;
        const plugins::HostRegistries registries{.tools = &tools,
                                                 .providers = &providers,
                                                 .commands = &commands,
                                                 .observers = observers.get(),
                                                 .permission_advisors = &permission_advisors,
                                                 .mention_resolvers = &mention_resolvers,
                                                 .services = &services,
                                                 .round_gates = &round_gates};
        agent::SessionRegistry::Options registry_options =
            agent::SessionRegistry::GuardOnly(attach_guard);
        registry_options.retention = retention;
        registry_options.project_commands = project_commands;
        registry_options.status_limits = status_limits;
        sessions = std::make_unique<agent::SessionRegistry>(
            *presets, wiring, registries, *db, agent::LoopConfig{}, common::DefaultLogger(),
            std::move(registry_options));
        rpc::SessionServiceImpl::Options service_options;
        service_options.presets = presets.get();
        service_options.pending_tasks = &pending_tasks;
        if (watch_catalog) {
            // main.cpp's wiring: the catalog's changes and the end of a
            // model-metadata fetch both signal the watch.
            catalog_watch = std::make_unique<rpc::CatalogWatch>(*presets, *sessions);
            catalog->SetChangedHook(catalog_watch->ChangedHook());
            pending_tasks.SetEndListener(catalog_watch->EndListener());
            service_options.catalog_watch = catalog_watch.get();
        }
        service_options.signal_router = &signal_router;
        service_options.project_commands = project_commands;
        config::SettingsConfig service_settings = config::LoadSettingsConfig(dir / "settings.json");
        service_settings.permissions = service_permissions;
        service = std::make_unique<rpc::SessionServiceImpl>(
            *sessions, *db, std::move(service_settings), common::DefaultLogger(), registries,
            std::move(service_options));

        socket = dir / "test.sock";
        server = std::make_unique<rpc::Server>(*service, socket, shutdown_grace);
        REQUIRE(server->listening());

        channel = grpc::CreateChannel(rpc::SocketTarget(socket), grpc::InsecureChannelCredentials());
        stub = v1::SessionService::NewStub(channel);
    }

    ~ServiceFixture() {
        stub.reset();
        channel.reset();
        if (server) server->Shutdown();
        server.reset();
        if (catalog_watch) {
            catalog->SetChangedHook({});
            pending_tasks.SetEndListener({});
            catalog_watch->Stop();
        }
        if (sessions) sessions->TerminateAll();
    }

    std::string CreateSession() { return CreateSessionWithSignals({}); }

    std::string CreateSessionWithSignals(const std::vector<std::string>& selectors) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_project_root((dir / "work").string());
        request.set_agent_preset("main");
        for (const auto& selector : selectors) request.add_signals(selector);
        v1::CreateSessionResponse response;
        const auto status = stub->CreateSession(&context, request, &response);
        REQUIRE(status.ok());
        return response.session().session_id();
    }

    commands::CommandRegistry commands;
    const commands::CommandRegistry* sessions_commands = nullptr;
    agent::MentionResolverRegistry mention_resolvers{common::DefaultLogger()};
    plugins::ServiceRegistry services;
    testing::TempDir tempdir;
    std::filesystem::path dir, socket;
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    std::shared_ptr<testing::ScriptedProviderScript> script;
    // The permission specs every preset resolves against (presets borrows
    // it): the real tools-fs spec, so a fake `read` is allowed the way the
    // shipped one is. Every other fake tool has no rule and asks.
    tools::PermissionModelRegistry permission_models = [] {
        tools::PermissionModelRegistry models;
        models.SetAttribution("tools-fs");
        models.RegisterSpec(tools_fs::MakePermissionSpec());
        models.ClearAttribution();
        return models;
    }();
    // The model catalog presets borrows; declared first so it outlives it.
    std::unique_ptr<config::ProvidersConfig> catalog;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<session::SessionDatabase> db;
    std::unique_ptr<agent::SessionRegistry> sessions;
    // The background work Presence lists (model-metadata fetches).
    lifetime::PendingTasks pending_tasks;
    // Set before Start() to run the catalog watch main.cpp runs.
    bool watch_catalog = false;
    std::unique_ptr<rpc::CatalogWatch> catalog_watch;
    std::unique_ptr<rpc::SessionServiceImpl> service;
    std::unique_ptr<rpc::Server> server;
    std::shared_ptr<grpc::Channel> channel;
    std::unique_ptr<v1::SessionService::Stub> stub;
    std::chrono::milliseconds attach_guard = std::chrono::seconds(10);
    // Set before Start(): the server's grace for in-flight RPCs on shutdown.
    std::chrono::milliseconds shutdown_grace = rpc::kShutdownGrace;
    // Set before Start() to run the retention sweeper (PruneSessions).
    std::optional<config::RetentionSettings> retention;
    // Set before Start(): the status hub's bounds (WatchSessions).
    agent::StatusHubLimits status_limits;
    // The registry's session wiring; set before Start() to wrap what
    // production builds.
    agent::SessionRegistry::SessionWiring wiring = rpc::FinishSessionWiring;
    // Signal subscriptions: tests register channels on it before Start().
    agent::SignalRouter signal_router;
    // Set by tests before Start(): settings.json's `permissions` the service
    // resolves sessions with (the advisor selection).
    config::PermissionSettings service_permissions;
    tools::PermissionAdvisorRegistry permission_advisors;
    // Request vetoes: tests register gates on it before Start().
    agent::RoundGateRegistry round_gates{common::DefaultLogger()};
    // The project half of the command catalog; set before Start(), outliving
    // the fixture's service.
    const commands::ProjectCommandSource* project_commands = nullptr;
};

v1::ClientEvent ChatTurn(const std::string& session_id, const std::string& text) {
    v1::ClientEvent event;
    event.set_session_id(session_id);
    event.mutable_chat_turn()->set_text(text);
    return event;
}

// S5.2: a bare stream drop now detaches rather than terminates, so tests that
// need the session actually GONE (resume-from-store, delete-after-close) must
// say so explicitly on the wire.
v1::ClientEvent EndSession(const std::string& session_id, v1::EndSession::Mode mode) {
    v1::ClientEvent event;
    event.set_session_id(session_id);
    event.mutable_end_session()->set_mode(mode);
    return event;
}

// Half-closes, then READS TO END OF STREAM before finishing.
//
// Draining is not politeness, it is required. gRPC's sync API blocks in Write()
// when the peer is not reading, so a client that calls Finish() with events
// still queued deadlocks both sides: the client waits for the RPC to complete,
// while the server's writer waits for the client to read. Every one of these
// tests hung on exactly that before this helper existed.
template <typename Stream>
grpc::Status DrainAndFinish(Stream& stream) {
    stream->WritesDone();
    v1::ServerEvent discarded;
    while (stream->Read(&discarded)) {
    }
    return stream->Finish();
}

// Reads until the turn terminator, collecting each event's payload case --
// the shape two streams' deliveries are asserted equal on. Per-subscriber
// notices (attach metadata, resync) are excluded: they are addressed to one
// stream, not part of the session's content order. Returns empty if the
// stream dies before the terminator.
template <typename Stream>
std::vector<v1::ServerEvent::PayloadCase> ReadUntilTurnCompleted(Stream& stream) {
    std::vector<v1::ServerEvent::PayloadCase> cases;
    v1::ServerEvent event;
    while (stream.Read(&event)) {
        const auto payload = event.payload_case();
        if (payload == v1::ServerEvent::kSessionMetadata ||
            payload == v1::ServerEvent::kResyncRequired) {
            continue;
        }
        cases.push_back(payload);
        if (payload == v1::ServerEvent::kTurnCompleted) return cases;
    }
    return {};
}

// Reads until the turn terminator. A test that wants the transcript on disk has
// to wait for the turn to finish, and TurnCompletedEvent is the only event that
// says so -- stop_reason arrives once per tool round, not once per turn.
template <typename Stream>
bool WaitForTurnCompleted(Stream& stream) {
    v1::ServerEvent event;
    while (stream.Read(&event)) {
        if (event.has_turn_completed()) return true;
        if (event.has_error()) return false;
    }
    return false;
}

// --- E5a test commands: one of each display mode, one of each kind ---------
//
// These live here rather than in fakes.hpp because their whole purpose is the
// Display()/ViewHint()/kind surface the wire tests below assert on.

class OpenViewCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "openview"; }
    std::string_view Summary() const override { return "opens a view"; }
    std::string_view Usage() const override { return "/openview"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandDisplay Display() const override {
        return commands::CommandDisplay::kView;
    }
    std::string_view ViewHint() const override { return "sessions"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("session list requested");
    }
};

class SilentOkCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "quietok"; }
    std::string_view Summary() const override { return "succeeds silently"; }
    std::string_view Usage() const override { return "/quietok"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandDisplay Display() const override {
        return commands::CommandDisplay::kSilent;
    }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("did a thing");
    }
};

// A View-displaying command that FAILS: the dispatcher must downgrade the
// result to the status line -- a failed view request has nothing to show.
class FailingViewCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "brokenview"; }
    std::string_view Summary() const override { return "fails with a view display"; }
    std::string_view Usage() const override { return "/brokenview"; }
    bool RunsBesideTurn() const override { return true; }
    commands::CommandDisplay Display() const override {
        return commands::CommandDisplay::kView;
    }
    std::string_view ViewHint() const override { return "sessions"; }
    commands::CommandResult Execute(commands::CommandContext&,
                                    const commands::CommandArgs&) override {
        return commands::CommandResult::Error("nope");
    }
};

// The prompt-shorthand contract, exactly as a real one would behave: Execute
// submits the interpolated prompt as the user turn and answers with an empty
// kOk. The reply arrives as ordinary turn output, never as a CommandResult.
class InterpolatingShorthand : public commands::PromptShorthandCommand {
public:
    std::string_view Name() const override { return "review"; }
    std::string_view Summary() const override { return "asks for a review"; }
    std::string_view Usage() const override { return "/review <topic>"; }
    commands::CommandResult Execute(commands::CommandContext& context,
                                    const commands::CommandArgs& args) override {
        std::string prompt = "review note:";
        for (const auto& word : args.positional) prompt += " " + word;
        if (!context.session().SubmitTurn(prompt)) {
            return commands::CommandResult::Error("the turn was refused");
        }
        return commands::CommandResult::Ok("submitted for review");
    }
};

// Dispatches one command invocation on an open stream and returns the matching
// CommandResult. Reads to end of stream afterwards via DrainAndFinish semantics
// at the call site.
template <typename Stream>
std::optional<v1::CommandResult> RunCommand(Stream& stream, const std::string& session_id,
                                            const std::string& name,
                                            const std::vector<std::string>& positional = {}) {
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    auto* command = invocation.mutable_command();
    command->set_request_id("cmd-1");
    command->set_name(name);
    for (const auto& word : positional) {
        command->mutable_args()->add_positional(word);
    }
    REQUIRE(stream->Write(invocation));

    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-1") {
            return event.command_result();
        }
    }
    return std::nullopt;
}

// Loopback stand-in for the System One endpoint, one pre-canned body per
// accepted connection (the tools_web_test LoopbackServer shape, kept
// file-local like every other helper in this suite).
class JevStubServer {
public:
    explicit JevStubServer(std::vector<std::string> bodies)
        : responses_(std::move(bodies)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 1) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }

    ~JevStubServer() {
        if (listen_fd_ >= 0) {
            // shutdown() first: on Linux, close() alone does not wake a thread
            // blocked in accept(), and the join below would hang forever.
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) thread_.join();
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/"; }

private:
    void Serve() {
        timeval tv{10, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (const auto& body : responses_) {
            int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) return;
            std::string request;
            char buffer[8192];
            while (request.find("\r\n\r\n") == std::string::npos) {
                ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                request.append(buffer, static_cast<std::size_t>(n));
            }
            std::string head = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n";
            head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
            head += "Connection: close\r\n\r\n";
            std::string bytes = head + body;
            std::size_t sent = 0;
            while (sent < bytes.size()) {
                ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, 0);
                if (n <= 0) break;
                sent += static_cast<std::size_t>(n);
            }
            ::close(fd);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::vector<std::string> responses_;
    std::thread thread_;
};

// The captured live responses, as the strings the stub answers with.
std::string JevFixtureBody(const std::string& name) {
    std::ifstream stream(std::filesystem::path(DECISION_ADVISOR_FIXTURE_DIR) / name);
    REQUIRE(stream.good());
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("a turn round-trips over a real channel", "[session_service]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hello from the model"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    REQUIRE_FALSE(session_id.empty());

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "hi")));

    // Read until the stream's stop event; the model's text arrives as deltas
    // reassembled client-side, exactly as a real client would see it.
    v1::ServerEvent event;
    bool saw_stream_event = false;
    while (stream->Read(&event)) {
        CHECK(event.session_id() == session_id);
        if (event.has_stream_event()) saw_stream_event = true;
        if (event.has_stream_event() && event.stream_event().has_message_stop()) break;
        if (event.has_error()) break;
    }
    (void)DrainAndFinish(stream);
    CHECK(saw_stream_event);
}

TEST_CASE("set_run_mode applies without a turn boundary", "[session_service][run_mode]") {
    // The wire path end to end: the event must NOT queue for the worker --
    // a mid-turn press has to gate the running turn's next tool call. The
    // turn here is parked on a permission prompt (the state a shift+tab to
    // bypass is usually pressed in); the mode flip must land while the
    // worker is parked, so the SAME turn's next gated call runs unasked --
    // and the confirming SessionMetadataEvent reaches the stream without a
    // TurnCompleted in between.
    ServiceFixture fixture;
    auto tool =
        std::make_unique<testing::FakeTool>("bash", "ran it");
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    std::string request_id;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            request_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());  // the worker is parked on the prompt

    // The press, as a raw wire event.
    v1::ClientEvent press;
    press.set_session_id(session_id);
    press.mutable_set_run_mode()->set_run_mode(v1::PERMISSION_RUN_MODE_BYPASS);
    REQUIRE(stream->Write(press));

    // The confirming metadata event arrives while the turn is STILL RUNNING
    // -- the old queued switch would have emitted nothing until the turn
    // ended.
    bool confirmed = false;
    while (stream->Read(&event)) {
        if (event.has_session_metadata()) {
            if (event.session_metadata().permission_mode() == "bypass") confirmed = true;
            break;
        }
        if (event.has_turn_completed()) break;  // must NOT be the trigger
    }
    CHECK(confirmed);

    // Answer the one open prompt; the turn's second gated call must not ask.
    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    auto* response = answer.mutable_permission_response();
    response->set_request_id(request_id);
    response->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    v1::ServerEvent terminal;
    bool second_ask = false;
    while (stream->Read(&terminal)) {
        if (terminal.has_permission_request()) second_ask = true;
        if (terminal.has_stream_event() && terminal.stream_event().has_message_stop()) break;
        if (terminal.has_error()) break;
    }
    (void)DrainAndFinish(stream);
    CHECK_FALSE(second_ask);
}

TEST_CASE("an unknown session id is refused", "[session_service]") {
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn("no-such-session", "hi")));
    const auto status = DrainAndFinish(stream);
    CHECK(status.error_code() == grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("CreateSession requires a project_root", "[session_service]") {
    // project_root is per-session and client-supplied: it is the boundary for
    // path confinement and bash's initial cwd, so defaulting it server-side
    // would silently point the agent at the server's own cwd.
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_agent_preset("main");
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
}

TEST_CASE("CreateSession: max_steps bounds the session's turns; negative is refused",
          "[session_service][max_steps]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("the answer"));
    fixture.Start();

    {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_project_root((fixture.dir / "work").string());
        request.set_agent_preset("main");
        request.set_max_steps(-1);
        v1::CreateSessionResponse response;
        CHECK(fixture.stub->CreateSession(&context, request, &response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }

    grpc::ClientContext create_context;
    v1::CreateSessionRequest request;
    request.set_project_root((fixture.dir / "work").string());
    request.set_agent_preset("main");
    request.set_max_steps(1);
    v1::CreateSessionResponse response;
    REQUIRE(fixture.stub->CreateSession(&create_context, request, &response).ok());
    const std::string session_id = response.session().session_id();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "go")));
    v1::ServerEvent event;
    bool hit = false;
    while (stream->Read(&event)) {
        if (event.has_turn_completed()) {
            hit = event.turn_completed().hit_max_turns();
            break;
        }
        if (event.has_error()) break;
    }
    (void)DrainAndFinish(stream);
    // One step: the first round is the last -- its nudge, a normal round's
    // request -- and its reply is the answer.
    CHECK(hit);
    REQUIRE(fixture.script->requests.size() == 1);
    CHECK(fixture.script->requests[0].tool_choice.kind == llm::ToolChoiceKind::Auto);
}

namespace {

// Refuses every request whose run options say {"stop": true}.
class OptionGate final : public agent::RoundGate {
public:
    std::optional<agent::RoundRefusal> Check(const agent::RoundGateRequest& request) override {
        std::lock_guard lock(mu);
        seen.push_back(request.options);
        if (request.options.is_object() && request.options.value("stop", false)) {
            return agent::RoundRefusal{"stopped by option", "option_stop"};
        }
        return std::nullopt;
    }
    std::mutex mu;
    std::vector<nlohmann::json> seen;
};

}  // namespace

TEST_CASE("CreateSession: plugin options reach that plugin's round gate; unknown or "
          "malformed ones are refused",
          "[session_service][round_gate]") {
    ServiceFixture fixture;
    auto gate = std::make_shared<OptionGate>();
    fixture.round_gates.SetAttribution("budget");
    fixture.round_gates.Register(gate);
    fixture.round_gates.ClearAttribution();
    fixture.Start();

    const auto create = [&](std::map<std::string, std::string> options, std::string* id) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_project_root((fixture.dir / "work").string());
        request.set_agent_preset("main");
        request.mutable_plugin_options()->insert(options.begin(), options.end());
        v1::CreateSessionResponse response;
        const auto status = fixture.stub->CreateSession(&context, request, &response);
        if (id != nullptr) *id = response.session().session_id();
        return status.error_code();
    };
    CHECK(create({{"nobody", R"({"a":1})"}}, nullptr) == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(create({{"budget", "[1,2]"}}, nullptr) == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(create({{"budget", "not json"}}, nullptr) == grpc::StatusCode::INVALID_ARGUMENT);

    std::string session_id;
    REQUIRE(create({{"budget", R"({"stop":true})"}}, &session_id) == grpc::StatusCode::OK);
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "go")));
    v1::ServerEvent event;
    std::string error;
    v1::StopReason stop = v1::STOP_REASON_UNSPECIFIED;
    while (stream->Read(&event)) {
        if (event.has_error()) error = event.error().message();
        if (event.has_turn_completed()) {
            stop = event.turn_completed().stop_reason();
            break;
        }
    }
    (void)DrainAndFinish(stream);
    CHECK(stop == v1::STOP_REASON_GUARDED);
    CHECK(error.find("'budget': stopped by option") != std::string::npos);
    CHECK(fixture.script->requests.empty());   // nothing was sent
    std::lock_guard lock(gate->mu);
    REQUIRE_FALSE(gate->seen.empty());
    CHECK(gate->seen.front() == nlohmann::json{{"stop", true}});
}

TEST_CASE("CreateSession: a remembered selection falls back instead of refusing",
          "[session_service][last_selection]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto create = [&](const std::string& agent, const std::string& model, bool remembered,
                            v1::CreateSessionResponse* response) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_project_root((fixture.dir / "work").string());
        request.set_agent_preset(agent);
        request.set_model(model);
        request.set_remembered_selection(remembered);
        return fixture.stub->CreateSession(&context, request, response);
    };

    // A choice made NOW that does not resolve is refused.
    {
        v1::CreateSessionResponse response;
        CHECK_FALSE(create("main", "main/gone", /*remembered=*/false, &response).ok());
    }
    // The same pick REMEMBERED starts without the stale model; the response
    // says what ran, so the client can forget the rest.
    {
        v1::CreateSessionResponse response;
        REQUIRE(create("main", "main/gone", /*remembered=*/true, &response).ok());
        CHECK(response.session().agent_preset() == "main");
        CHECK(response.session().model().empty());
    }
    // A remembered model that is not even a reference falls back the same way.
    {
        v1::CreateSessionResponse response;
        REQUIRE(create("main", "not-a-reference", /*remembered=*/true, &response).ok());
        CHECK(response.session().model().empty());
    }
    // A stale remembered agent falls back to default_agent_preset.
    {
        v1::CreateSessionResponse response;
        REQUIRE(create("deleted-preset", "", /*remembered=*/true, &response).ok());
        CHECK(response.session().agent_preset() == "main");
    }
    // A remembered pick that still resolves is honored as is.
    {
        v1::CreateSessionResponse response;
        REQUIRE(create("main", "main/test-model", /*remembered=*/true, &response).ok());
        CHECK(response.session().model() == "main/test-model");
    }
    // Regression (placement m178): a stale agent dropped the model with it,
    // though the model still resolved.
    {
        v1::CreateSessionResponse response;
        REQUIRE(create("deleted-preset", "main/test-model", /*remembered=*/true, &response).ok());
        CHECK(response.session().agent_preset() == "main");
        CHECK(response.session().model() == "main/test-model");
    }
}

TEST_CASE("CreateSession with no agent and no usable default names the choices",
          "[session_service][defaults]") {
    ServiceFixture fixture;
    fixture.Write("settings.json", nlohmann::json{{"default_model", "main/test-model"}}.dump());
    fixture.Write("agents/plan.md", "---\nname: plan\nplugins:\n"
                                    "  tools-bash: {enabled_tools: [bash]}\n"
                                    "  tools-fs: {enabled_tools: [read]}\n"
                                    "  test: {enabled_tools: [manual_tool, auto_tool]}\n---\n"
                                    "Plan.\n");
    fixture.Start();

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_project_root((fixture.dir / "work").string());
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("main, plan") != std::string::npos);

    // The listing says there is no default, so the client knows to ask.
    grpc::ClientContext list_context;
    v1::ListAgentPresetsRequest list_request;
    v1::ListAgentPresetsResponse listed;
    REQUIRE(fixture.stub->ListAgentPresets(&list_context, list_request, &listed).ok());
    CHECK(listed.default_agent_preset().empty());
    CHECK(listed.presets_size() == 2);
}

TEST_CASE("CreateSession refuses a project_root that is not an existing directory",
          "[session_service]") {
    // project_root is the confinement boundary; validating it here means a bad
    // client-supplied path fails fast with a reason instead of surfacing later
    // as confusing tool errors.
    ServiceFixture fixture;
    fixture.Start();

    // A path that does not exist.
    {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_agent_preset("main");
        request.set_project_root((fixture.dir / "no-such-dir").string());
        v1::CreateSessionResponse response;
        const auto status = fixture.stub->CreateSession(&context, request, &response);
        CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
        CHECK(status.error_message().find("not an existing directory") != std::string::npos);
    }
    // A path that exists but is a file, not a directory.
    {
        const auto file = fixture.dir / "work" / "a-file.txt";
        { std::ofstream(file) << "x"; }
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_agent_preset("main");
        request.set_project_root(file.string());
        v1::CreateSessionResponse response;
        const auto status = fixture.stub->CreateSession(&context, request, &response);
        CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    }
}

TEST_CASE("CreateSession refuses a project_root it cannot write", "[session_service]") {
    // POSIX access(2): this libc++ ships no std::filesystem writability probe.
    // Skipped when the check is meaningless (e.g. root bypasses mode bits).
    ServiceFixture fixture;
    fixture.Start();

    const auto ro = fixture.dir / "read-only-work";
    std::filesystem::create_directories(ro);
    REQUIRE(::chmod(ro.c_str(), 0555) == 0);
    if (::access(ro.c_str(), W_OK) == 0) {  // likely root: mode bits do not apply
        ::chmod(ro.c_str(), 0755);
        return;
    }

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_agent_preset("main");
    request.set_project_root(ro.string());
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);
    ::chmod(ro.c_str(), 0755);  // restore before fixture teardown

    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("not writable") != std::string::npos);
}

TEST_CASE("an unknown preset or model the request names is its own error, with the reason",
          "[session_service]") {
    // `minimal run --agent typo` is a usage error (exit 64), not a server
    // that cannot run the session (69): on a start, a resume and a fork.
    ServiceFixture fixture;
    fixture.Write("agents/broken.md", "---\nname: broken\nmode: sideways\n---\nBroken.\n");
    fixture.Start();
    const auto create = [&](const std::string& session_id, const std::string& preset,
                            const std::string& model) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        if (session_id.empty()) request.set_project_root((fixture.dir / "work").string());
        request.set_session_id(session_id);
        request.set_agent_preset(preset);
        request.set_model(model);
        v1::CreateSessionResponse response;
        return fixture.stub->CreateSession(&context, request, &response);
    };

    auto status = create("", "nonexistent", "");
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(status.error_message().find("nonexistent") != std::string::npos);
    status = create("", "main", "main/no-such-model");
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(status.error_message().find("main/no-such-model") != std::string::npos);

    const std::string id = fixture.CreateSession();
    fixture.sessions->Terminate(id);
    status = create(id, "nonexistent", "");
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(status.error_message().find("nonexistent") != std::string::npos);
    status = create(id, "", "main/no-such-model");
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(status.error_message().find("main/no-such-model") != std::string::npos);
    CHECK(fixture.db->GetSession(id)->agent_preset == "main");  // nothing was stored
    CHECK_FALSE(fixture.db->GetSession(id)->model);

    const auto sessions_before = fixture.db->ListSessions({}).size();
    for (const auto& [preset, model] : std::vector<std::pair<std::string, std::string>>{
             {"nonexistent", ""}, {"", "main/no-such-model"}}) {
        grpc::ClientContext context;
        v1::ForkSessionRequest fork;
        fork.set_source_session_id(id);
        fork.set_agent_preset(preset);
        fork.set_model(model);
        v1::ForkSessionResponse forked;
        CHECK(fixture.stub->ForkSession(&context, fork, &forked).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }
    CHECK(fixture.db->ListSessions({}).size() == sessions_before);  // no fork row left

    // One the request did not name -- the stored preset, since deleted -- is
    // the server's precondition, and naming another is the way back in.
    const auto orphan =
        fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");
    status = create(orphan.session_id, "", "");
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("deleted") != std::string::npos);
    // The stored model, since removed, likewise.
    const auto stale = fixture.db->CreateSession("stale", (fixture.dir / "work").string(), "main",
                                                 std::string("main/gone"));
    status = create(stale.session_id, "", "");
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("main/gone") != std::string::npos);
    // And a named preset that exists but does not parse is the configuration's.
    status = create("", "broken", "");
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("broken") != std::string::npos);
}

TEST_CASE("a permission prompt is answered over the wire", "[session_service]") {
    // The round-trip the bidi stream exists for: the server pauses mid-turn,
    // asks, and blocks until a human answers.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    bool answered = false;
    bool saw_finished_tool = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            const auto& request = event.permission_request();
            CHECK(request.tool_name() == "bash");
            CHECK(request.summary() == "run make");
            REQUIRE(request.grants_size() == 1);
            CHECK(request.grants(0).label() == "/usr/bin/make *");
            CHECK(request.complete());

            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(request.request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            REQUIRE(stream->Write(answer));
            answered = true;
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            saw_finished_tool = true;
            break;
        }
    }
    (void)DrainAndFinish(stream);

    CHECK(answered);
    CHECK(saw_finished_tool);
}

TEST_CASE("answering a permission prompt dismisses every other subscriber's copy",
          "[session_service][S5]") {
    // S5.3: two clients attached to one session both see the prompt; whichever
    // answers first resolves it (Resolve()'s winner tracking), and the OTHER
    // gets PromptResolvedEvent so its modal does not sit on a dead question.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context_a;
    auto stream_a = fixture.stub->OpenSession(&context_a);

    // B attaches BEFORE A starts the turn. A later subscriber is replayed
    // nothing it missed (EventBroadcaster::Subscribe hands it a late_attach
    // resync instead), so a B attaching after the prompt went out would sit
    // in its Read below forever. Attaching after the turn only ever worked
    // because the scripted turn usually took longer than B's attach round
    // trip; under load it did not (~1% of runs on macOS, ~9% on Linux).
    // Reading B's SessionMetadataEvent proves its subscription is live: the
    // server subscribes the stream before emitting it.
    grpc::ClientContext context_b;
    auto stream_b = fixture.stub->OpenSession(&context_b);
    v1::ClientEvent attach_b;
    attach_b.set_session_id(session_id);
    attach_b.mutable_attach();
    REQUIRE(stream_b->Write(attach_b));
    v1::ServerEvent metadata_b;
    REQUIRE(stream_b->Read(&metadata_b));  // the attach-time SessionMetadataEvent

    REQUIRE(stream_a->Write(ChatTurn(session_id, "build it")));

    // Stream A drives the turn and sees the permission_request; stream B sees
    // the same request (broadcast) but never answers it.
    std::string request_id;
    v1::ServerEvent event_a;
    while (stream_a->Read(&event_a)) {
        if (event_a.has_permission_request()) {
            request_id = event_a.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());

    v1::ServerEvent event_b;
    bool b_saw_request = false;
    while (stream_b->Read(&event_b)) {
        if (event_b.has_permission_request()) {
            CHECK(event_b.permission_request().request_id() == request_id);
            b_saw_request = true;
            break;
        }
    }
    REQUIRE(b_saw_request);

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    auto* response = answer.mutable_permission_response();
    response->set_request_id(request_id);
    response->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream_a->Write(answer));

    // B, having never answered, sees PromptResolvedEvent for the same id.
    bool b_saw_resolved = false;
    while (stream_b->Read(&event_b)) {
        if (event_b.has_prompt_resolved()) {
            CHECK(event_b.prompt_resolved().request_id() == request_id);
            b_saw_resolved = true;
            break;
        }
    }
    CHECK(b_saw_resolved);

    (void)DrainAndFinish(stream_a);
    (void)DrainAndFinish(stream_b);
}

TEST_CASE("a late attach's resync carries the open prompt and the owed answers, and the "
          "prompt reaches it once",
          "[session_service][resync]") {
    // The wire half of the resync snapshot: a client attaching while the
    // worker is parked on a prompt hears, in the notice, what is still open
    // and what is still owed, and gets the prompt itself behind it.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context_a;
    auto stream_a = fixture.stub->OpenSession(&context_a);
    REQUIRE(stream_a->Write(ChatTurn(session_id, "build it")));
    std::string request_id;
    v1::ServerEvent event_a;
    while (stream_a->Read(&event_a)) {
        if (event_a.has_permission_request()) {
            request_id = event_a.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());
    // A switch queued behind the parked turn: owed an answer until it runs.
    v1::ClientEvent pick;
    pick.set_session_id(session_id);
    pick.mutable_set_model()->set_request_id("pick-1");
    pick.mutable_set_model()->set_model("main/test-model");
    REQUIRE(stream_a->Write(pick));
    // Accepted on A's reader before B attaches, so B's notice must list it.
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    auto& transport = rpc::StreamAttachment::TransportOf(*session);
    const auto pick_deadline = std::chrono::steady_clock::now() + 30s;
    while (transport.in_flight().Snapshot().empty() &&
           std::chrono::steady_clock::now() < pick_deadline) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(transport.in_flight().Snapshot() == std::vector<std::string>{"pick-1"});

    grpc::ClientContext context_b;
    auto stream_b = fixture.stub->OpenSession(&context_b);
    v1::ClientEvent attach_b;
    attach_b.set_session_id(session_id);
    attach_b.mutable_attach();
    REQUIRE(stream_b->Write(attach_b));

    std::optional<v1::ResyncRequiredEvent> resync;
    int prompts = 0;
    v1::ServerEvent event_b;
    while (stream_b->Read(&event_b)) {
        if (event_b.has_resync_required()) resync = event_b.resync_required();
        if (event_b.has_permission_request()) {
            CHECK(event_b.permission_request().request_id() == request_id);
            ++prompts;
            break;
        }
    }
    REQUIRE(resync.has_value());
    CHECK(resync->reason() == "late_attach");
    CHECK(resync->turn_in_flight());
    REQUIRE(resync->has_snapshot());
    REQUIRE(resync->snapshot().open_prompts_size() == 1);
    CHECK(resync->snapshot().open_prompts(0) == request_id);
    REQUIRE(resync->snapshot().commands_in_flight_size() == 1);
    CHECK(resync->snapshot().commands_in_flight(0) == "pick-1");

    // B answers the replayed prompt: it is the live one.
    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    auto* response = answer.mutable_permission_response();
    response->set_request_id(request_id);
    response->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream_b->Write(answer));
    // Every copy B was sent precedes its dismissal: one copy, not two (the
    // attach-time replay and the notice's replay are the same prompt).
    while (stream_b->Read(&event_b)) {
        if (event_b.has_permission_request()) ++prompts;
        if (event_b.has_prompt_resolved() && event_b.prompt_resolved().request_id() == request_id) {
            break;
        }
    }
    CHECK(prompts == 1);
    bool completed = false;
    bool pick_answered = false;
    while (stream_a->Read(&event_a)) {
        if (event_a.has_turn_completed()) completed = true;
        if (event_a.has_command_result() && event_a.command_result().request_id() == "pick-1") {
            pick_answered = true;
        }
        if (completed && pick_answered) break;
    }
    CHECK(completed);
    CHECK(pick_answered);

    (void)DrainAndFinish(stream_a);
    (void)DrainAndFinish(stream_b);
}

TEST_CASE("a duplicate permission answer from a second client is a harmless no-op",
          "[session_service][S5]") {
    // The other half of first-answer-wins: B answering AFTER A already did
    // must not crash, double-broadcast, or override A's decision.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context_a;
    auto stream_a = fixture.stub->OpenSession(&context_a);
    REQUIRE(stream_a->Write(ChatTurn(session_id, "build it")));

    std::string request_id;
    v1::ServerEvent event_a;
    while (stream_a->Read(&event_a)) {
        if (event_a.has_permission_request()) {
            request_id = event_a.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());

    v1::ClientEvent allow;
    allow.set_session_id(session_id);
    allow.mutable_permission_response()->set_request_id(request_id);
    allow.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream_a->Write(allow));

    // A retransmit (a duplicate DENY): must not flip the already-granted
    // decision, and must not crash dispatch. There is only one stream, so this
    // just proves the server does not choke on it -- the winner-only-broadcast
    // behavior itself is covered above with a second, non-answering client.
    v1::ClientEvent deny;
    deny.set_session_id(session_id);
    deny.mutable_permission_response()->set_request_id(request_id);
    deny.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_DENY);
    REQUIRE(stream_a->Write(deny));

    bool saw_finished_tool = false;
    while (stream_a->Read(&event_a)) {
        if (event_a.has_tool_execution() && !event_a.tool_execution().started()) {
            saw_finished_tool = true;
            break;
        }
    }
    (void)DrainAndFinish(stream_a);
    CHECK(saw_finished_tool);  // ran, i.e. the first answer (ALLOW) is the one that stuck
}

TEST_CASE("a denial over the wire produces an error result, not a hang", "[session_service]") {
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("gave up"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    bool tool_reported_error = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_DENY);
            REQUIRE(stream->Write(answer));
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            tool_reported_error = event.tool_execution().is_error();
            break;
        }
    }
    (void)DrainAndFinish(stream);

    // The turn continued after the refusal rather than deadlocking, and the
    // refusal reached the model as an error result.
    CHECK(tool_reported_error);
}

TEST_CASE("a session grant silences the second prompt", "[session_service]") {
    // Consent scoping surviving SERIALISATION, which until now was only ever
    // proven in-process. Two identical tool calls: the first prompts and is
    // granted, the second must run unprompted.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"run make", {{"bash:/usr/bin/make", "/usr/bin/make *"}}, true});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("built twice"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it twice")));

    int prompts = 0;
    int finished_tools = 0;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            ++prompts;
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            // Take the offered grant -- "allow /usr/bin/make * this session".
            for (const auto& grant : event.permission_request().grants()) {
                response->add_granted_keys(grant.key());
            }
            REQUIRE(stream->Write(answer));
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            if (++finished_tools == 2) break;
        }
    }
    (void)DrainAndFinish(stream);

    CHECK(finished_tools == 2);
    CHECK(prompts == 1);  // the grant covered the second call
}

TEST_CASE("an incomplete disclosure prompts every time", "[session_service]") {
    // The vacuous-satisfaction guard, asserted across the wire: a command that
    // cannot be named must never be treated as "nothing to check, so check
    // passed", no matter how many grants are held.
    ServiceFixture fixture;
    auto tool = std::make_unique<testing::FakeTool>("bash", "ran it");
    tool->set_disclosure({"eval something", {{"bash:/bin/eval", "/bin/eval *"}}, false});
    fixture.tools.Register(std::move(tool));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "eval $X"}}));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "eval $X"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "go")));

    int prompts = 0;
    int finished_tools = 0;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            CHECK_FALSE(event.permission_request().complete());
            ++prompts;
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            for (const auto& grant : event.permission_request().grants()) {
                response->add_granted_keys(grant.key());
            }
            REQUIRE(stream->Write(answer));
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            if (++finished_tools == 2) break;
        }
    }
    (void)DrainAndFinish(stream);

    CHECK(finished_tools == 2);
    CHECK(prompts == 2);  // granted both times, and asked both times anyway
}

TEST_CASE("closing the stream detaches rather than terminates", "[session_service][S5]") {
    // S5.2: a bare drop is now the graceful form of leaving, not an implicit
    // terminate -- a crashed terminal must not destroy in-flight work. The
    // session stays live in the registry with zero subscribers.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hi")));
        v1::ServerEvent event;
        stream->Read(&event);
        (void)DrainAndFinish(stream);
    }

    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (session->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK_FALSE(session->terminated());
    CHECK_FALSE(session->has_subscribers());
    CHECK(fixture.sessions->Find(session_id) == session);
}

TEST_CASE("an explicit TERMINATE ends the session for good", "[session_service][S5]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hi")));
        v1::ServerEvent event;
        stream->Read(&event);
        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!session->terminated() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(session->terminated());
    CHECK(fixture.sessions->Find(session_id) == nullptr);
}

TEST_CASE("EndSession as the very first event on a stream still detaches",
          "[session_service][S5]") {
    // session_id and end_session are both fields on one ClientEvent, so a
    // client can name the session and leave it in the same message -- the
    // read loop must special-case first-event EndSession exactly like every
    // later one, not silently swallow it via Dispatch (which has no case for
    // it and would leave the stream sitting in the read loop instead).
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::DETACH)));
    const auto status = DrainAndFinish(stream);
    CHECK(status.ok());
    CHECK_FALSE(session->terminated());
}

TEST_CASE("a command never makes the stream reader wait on the project catalog",
          "[session_service][commands]") {
    // Regression (wire M21): DispatchCommand called ProjectCommandSource::For
    // on the stream's reader thread, which fingerprints the project's command
    // files and may rebuild through plugin hooks. A slow filesystem stalled
    // every later event of the stream -- permission answers included. Here
    // the fingerprint blocks until released: the reader must still take the
    // pause that follows the command, and the command is answered once the
    // catalog resolves.
    struct GatedProvider : commands::ProjectCommandProvider {
        void RegisterProjectCommands(commands::CommandRegistry&,
                                     const std::filesystem::path&) const override {}
        std::string ProjectCommandsFingerprint(const std::filesystem::path&) const override {
            std::unique_lock<std::mutex> lock(mutex);
            entered = true;
            cv.notify_all();
            cv.wait(lock, [this] { return released; });
            return "fp";
        }
        // Whether the catalog is parked in the gate, waiting up to `bound`.
        bool WaitEntered(std::chrono::seconds bound) const {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, bound, [this] { return entered; });
        }
        void Release() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                released = true;
            }
            cv.notify_all();
        }
        mutable std::mutex mutex;
        mutable std::condition_variable cv;
        mutable bool entered = false;
        bool released = false;
    };
    GatedProvider provider;
    const commands::ProjectCommandSource source(provider);
    ServiceFixture fixture;
    // Declared after the fixture, so destroyed before it: a failure that skips
    // the Release below must not leave the fixture's teardown joining a
    // worker or pool thread parked on the gate.
    struct ReleaseOnExit {
        GatedProvider& provider;
        ~ReleaseOnExit() { provider.Release(); }
    } release_on_exit{provider};
    fixture.project_commands = &source;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    // A reader stuck in the catalog would otherwise hang this test, not fail it.
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent command;
    command.set_session_id(session_id);
    command.mutable_command()->set_request_id("cmd-1");
    command.mutable_command()->set_name("no-such-command");
    REQUIRE(stream->Write(command));
    // The catalog is parked in the gate BEFORE the pause is sent: the pause
    // the reader takes below is then taken while the catalog is blocked, not
    // merely before the command got that far.
    REQUIRE(provider.WaitEntered(std::chrono::seconds(60)));
    v1::ClientEvent pause;
    pause.set_session_id(session_id);
    pause.mutable_set_paused()->set_paused(true);
    REQUIRE(stream->Write(pause));

    // The pause lands while the catalog is still blocked.
    v1::ServerEvent event;
    bool paused = false;
    while (!paused && stream->Read(&event)) {
        CHECK_FALSE(event.has_command_result());  // the catalog has not answered yet
        paused = event.has_session_metadata() && event.session_metadata().paused();
    }
    REQUIRE(paused);

    provider.Release();
    std::optional<v1::CommandResult> result;
    while (!result && stream->Read(&event)) {
        if (event.has_command_result()) result = event.command_result();
    }
    REQUIRE(result.has_value());
    CHECK(result->request_id() == "cmd-1");
    CHECK(result->status() == v1::COMMAND_STATUS_ERROR);
    (void)DrainAndFinish(stream);
}

TEST_CASE("ListCommands names a stored session's project commands, not only a live one's",
          "[session_service][commands]") {
    // Regression (rbr m172): the session id resolved its root only through the
    // live registry, so a tab on a session not resumed yet lost its project
    // commands from autocomplete.
    struct OneCommand : commands::ProjectCommandProvider {
        void RegisterProjectCommands(commands::CommandRegistry& registry,
                                     const std::filesystem::path& root) const override {
            if (std::filesystem::weakly_canonical(root) ==
                std::filesystem::weakly_canonical(expected)) {
                registry.Register(std::make_unique<FailingViewCommand>());
            }
        }
        std::string ProjectCommandsFingerprint(const std::filesystem::path&) const override {
            return "fp";
        }
        std::filesystem::path expected;
    };
    // Declared before the fixture, so destroyed after it: the service and
    // its sessions hold pointers to the source until the fixture is gone.
    OneCommand provider;
    const commands::ProjectCommandSource source(provider);
    ServiceFixture fixture;
    provider.expected = fixture.dir / "work";
    fixture.project_commands = &source;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    fixture.sessions->Terminate(session_id);
    REQUIRE(fixture.sessions->Find(session_id) == nullptr);

    grpc::ClientContext context;
    v1::ListCommandsRequest request;
    request.set_session_id(session_id);
    v1::ListCommandsResponse response;
    REQUIRE(fixture.stub->ListCommands(&context, request, &response).ok());
    const bool listed =
        std::any_of(response.commands().begin(), response.commands().end(),
                    [](const v1::CommandInfo& info) { return info.name() == "brokenview"; });
    CHECK(listed);
}

TEST_CASE("ListCommands answers a failing project slice with INTERNAL and its reason",
          "[session_service][commands]") {
    // Review (ret m113): the project slice ran outside any try, so a throw
    // (the trust stat, a plugin's fingerprint, an allocation) left the
    // handler to gRPC's catch-all: UNKNOWN, the reason lost.
    struct Throwing : commands::ProjectCommandProvider {
        void RegisterProjectCommands(commands::CommandRegistry&,
                                     const std::filesystem::path&) const override {}
        std::string ProjectCommandsFingerprint(const std::filesystem::path&) const override {
            throw std::runtime_error("the command files could not be read");
        }
    };
    Throwing provider;
    const commands::ProjectCommandSource source(provider);
    ServiceFixture fixture;
    fixture.project_commands = &source;
    fixture.Start();

    grpc::ClientContext context;
    v1::ListCommandsRequest request;
    request.set_project_root((fixture.dir / "work").string());
    v1::ListCommandsResponse response;
    const grpc::Status status = fixture.stub->ListCommands(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::INTERNAL);
    CHECK(status.error_message().find("could not be read") != std::string::npos);
}

TEST_CASE("an EndSession with an unset or unknown mode is refused, never read as TERMINATE",
          "[session_service][S5]") {
    // Regression (wire M22): the mode was tested `!= DETACH`, so an unset mode
    // or one a newer client knows and this server does not stopped the
    // session. Both positions are covered: the first event and a later one.
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    constexpr int kUnknownMode = 7;  // no such EndSession::Mode value
    for (const auto mode :
         {v1::EndSession::MODE_UNSPECIFIED, static_cast<v1::EndSession::Mode>(kUnknownMode)}) {
        for (const bool as_first_event : {true, false}) {
            CAPTURE(static_cast<int>(mode), as_first_event);
            grpc::ClientContext context;
            auto stream = fixture.stub->OpenSession(&context);
            if (!as_first_event) {
                v1::ClientEvent attach;
                attach.set_session_id(session_id);
                attach.mutable_attach();
                REQUIRE(stream->Write(attach));
            }
            REQUIRE(stream->Write(EndSession(session_id, mode)));
            const auto status = DrainAndFinish(stream);
            CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
            CHECK_FALSE(session->terminated());
            CHECK(fixture.sessions->Find(session_id) == session);
        }
    }
}

namespace {

// A transport the RPC layer cannot narrow to its EventTranslator, so every
// StreamAttachment against it throws -- the one deterministic way to make an
// attach fail. Events still reach the real transport underneath.
class ForeignTransport : public agent::SessionTransport {
public:
    explicit ForeignTransport(std::shared_ptr<agent::SessionTransport> inner)
        : inner_(std::move(inner)) {}
    bool Publish(const agent::SessionEvent& event) override { return inner_->Publish(event); }
    void CancelPending() override { inner_->CancelPending(); }
    void ShutdownPending() override { inner_->ShutdownPending(); }
    void BindTurnCancelled(std::function<bool()> is_cancelled) override {
        inner_->BindTurnCancelled(std::move(is_cancelled));
    }
    void Close() override { inner_->Close(); }

private:
    std::shared_ptr<agent::SessionTransport> inner_;
};

}  // namespace

TEST_CASE("a stream attaching to a terminating session is refused, not left silent",
          "[session_service][S5]") {
    // The session is still findable but already torn down -- the state a
    // Terminate racing the attach leaves. Its broadcaster is closed, so the
    // subscription comes back closed: the stream must end NOT_FOUND rather
    // than sit open delivering nothing. (The race itself has no seam to hold
    // open; this pins what the attach-time check answers.)
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    session->Terminate();
    REQUIRE(fixture.sessions->Find(session_id) == session);

    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 5s);
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "hi")));
    v1::ServerEvent event;
    while (stream->Read(&event)) {
    }
    CHECK(stream->Finish().error_code() == grpc::StatusCode::NOT_FOUND);
    // Refused, and nothing left behind: no subscriber counts it as attached.
    CHECK_FALSE(session->has_subscribers());
}

TEST_CASE("a turn shorter than a reaper sweep still re-announces idle",
          "[session_service][idle]") {
    // The idle mark only re-armed when a sweep happened to see the session
    // busy, so a turn that started and ended between two sweeps left it
    // "reported" and the settle after it went unannounced -- an until-idle
    // client waited forever. The second turn here is submitted right after
    // an announcement (which follows a sweep) and finishes in milliseconds,
    // long before the next sweep.
    ServiceFixture fixture;
    fixture.attach_guard = 1s;  // sweeps every 250 ms
    fixture.Script(testing::TextResponse("one"));
    fixture.Script(testing::TextResponse("two"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 20s);
    auto stream = fixture.stub->OpenSession(&context);

    const auto turn_then_idle = [&](const std::string& text) {
        if (!stream->Write(ChatTurn(session_id, text))) return false;
        bool completed = false;
        v1::ServerEvent event;
        while (stream->Read(&event)) {
            if (event.has_turn_completed()) completed = true;
            if (event.has_session_idle() && completed) return true;
        }
        return false;
    };
    REQUIRE(turn_then_idle("first"));
    CHECK(turn_then_idle("second"));

    context.TryCancel();
    (void)stream->Finish();
}

TEST_CASE("a stream whose attach fails leaves the session alone", "[session_service][S5]") {
    // The failure handler terminates only a stream's SOLE subscription, and a
    // failed attach used to count as one: the session -- its other clients,
    // its detached in-flight work -- was killed by a stream that never
    // subscribed to it.
    ServiceFixture fixture;
    fixture.wiring = [](agent::SessionParams& params) {
        rpc::FinishSessionWiring(params);
        params.transport = std::make_shared<ForeignTransport>(std::move(params.transport));
    };
    fixture.Script(testing::TextResponse("still here"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "hi")));
    const auto status = DrainAndFinish(stream);
    CHECK(status.error_code() == grpc::StatusCode::INTERNAL);
    CHECK_FALSE(session->terminated());
    CHECK_FALSE(session->has_subscribers());
    CHECK(fixture.sessions->Find(session_id) == session);
    // Not just alive: still working. (Every stream fails to attach to this
    // transport, so the turn comes in through the session itself.)
    REQUIRE(session->SubmitTurn("and now?"));
    CHECK(session->WaitForIdleForTesting(5s));
    std::lock_guard<std::mutex> lock(fixture.script->mu);
    REQUIRE_FALSE(fixture.script->requests.empty());   // the turn reached the provider
    CHECK(llm::TextOf(fixture.script->requests.back().messages.back()) == "and now?");
}

TEST_CASE("client::SessionClient::Stream::Detach leaves the session running",
          "[session_service][S5]") {
    // The real client-side call S5.4 adds: quit's teardown uses this instead
    // of the destructive Close(). Driven through the real channel, unlike the
    // proto-level EndSession(...) helper other S5 tests use directly.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    auto stream = client.MakeStream([](const v1::ServerEvent&) {});
    REQUIRE(stream->Attach(session_id).has_value());
    stream->Resume();

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!session->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(session->has_subscribers());

    stream->Detach();

    CHECK(stream->status().ok());
    CHECK_FALSE(session->terminated());
    CHECK_FALSE(session->has_subscribers());
    CHECK(fixture.sessions->Find(session_id) == session);
}

TEST_CASE("Detach before Resume reaps the stream instead of hanging",
          "[session_service][S5]") {
    // The bug: Detach() on a stream whose Resume() never ran skipped its
    // whole bounded-wait-then-cancel block (nothing to wait on -- no writer
    // thread exists yet) and fell straight to a raw Finish(), with no cancel
    // ever issued. The naming event this stream's Attach() queued was never
    // sent (no writer thread ever ran to send it), so the server's handler
    // sat forever in its own Read() waiting for it, and Finish() blocked
    // right along with it -- quit hung forever whenever a subagent spawn
    // (AttachTab) raced a shutdown (DetachAllTabs) landing between
    // registering the tab and calling Resume() (the exact window
    // AttachTab's own comment names).
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    auto client = std::make_shared<minimal::client::SessionClient>(
        rpc::SocketTarget(fixture.socket));
    auto stream = client->MakeStream([](const v1::ServerEvent&) {});
    REQUIRE(stream->Attach(session_id).has_value());
    // Deliberately no stream->Resume() here.

    // A hang is the failure mode under test, so this runs on a detached
    // thread the callable owns by shared_ptr (see deadline.hpp) rather than
    // blocking the test itself if the bug regresses.
    auto result = minimal::testing::RunInBackground([client, stream] {
        stream->Detach();
        return true;
    });
    REQUIRE(result.WaitFor(std::chrono::seconds(2)));
}

TEST_CASE("Resume after Detach never launches threads on an already-closed stream",
          "[session_service][S5]") {
    // The other half of the same race: if Resume() runs AFTER a concurrent
    // Detach() already closed the stream, it used to launch reader_/writer_
    // anyway (the old resumed_.exchange(true) never checked closed_). On a
    // stream whose last owner drops it right after, ~Stream's Close() is
    // then a no-op (already latched by Detach()) and the destructor destroys
    // the now-joinable thread members: std::terminate.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    auto stream = client.MakeStream([](const v1::ServerEvent&) {});
    REQUIRE(stream->Attach(session_id).has_value());

    stream->Detach();
    // The never-resumed path cancels before Finish() (unlike the graceful,
    // writer-flushes-EndSession path a resumed stream takes) -- CANCELLED is
    // the correct, expected status here, not OK. The real assertion is that
    // this line was ever reached at all: pre-fix, Detach() blocked forever.
    CHECK_FALSE(stream->status().ok());

    stream->Resume();   // must be a safe no-op, never launch threads on a closed stream
    CHECK_FALSE(stream->resumed());
    // The real assertion is that falling off the end of this test destroys
    // `stream` (and `client`) with no joinable thread ever created --
    // std::terminate would otherwise take the whole test binary down.
}

TEST_CASE("Send refuses on a stream detached before it was resumed", "[session_service][S5]") {
    // Send()'s contract is false once the stream is closing or closed -- what
    // the TUI's send paths rely on to say "cannot send". The never-resumed
    // Detach closed the stream without latching closing_, so Send() went on
    // queueing into a stream that would never write and reporting success.
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    auto stream = client.MakeStream([](const v1::ServerEvent&) {});
    REQUIRE(stream->Attach(session_id).has_value());

    stream->Detach();
    CHECK_FALSE(stream->Send(ChatTurn(session_id, "too late")));
}

namespace {

// A server whose first OpenSession stream reads its naming event and then
// never reads or finishes again -- the wedge that pushes Detach past its bound
// into a cancel. Every later stream's first event is recorded and answered.
class WedgingSessionService final : public v1::SessionService::Service {
public:
    grpc::Status OpenSession(
        grpc::ServerContext* context,
        grpc::ServerReaderWriter<v1::ServerEvent, v1::ClientEvent>* stream) override {
        v1::ClientEvent first;
        if (!stream->Read(&first)) return grpc::Status::OK;
        if (streams_.fetch_add(1) == 0) {
            while (!context->IsCancelled()) std::this_thread::sleep_for(10ms);
            return grpc::Status::CANCELLED;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        later_first_events_.push_back(std::move(first));
        return grpc::Status::OK;
    }

    std::vector<v1::ClientEvent> later_first_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return later_first_events_;
    }

private:
    std::atomic<int> streams_{0};
    mutable std::mutex mutex_;
    std::vector<v1::ClientEvent> later_first_events_;
};

}  // namespace

TEST_CASE("a TERMINATE cancelled past Detach's bound is resent, not downgraded to a detach",
          "[session_service][S5]") {
    // Past the bound Detach cancels the call, which can drop the queued
    // EndSession{TERMINATE} -- and the server reads a bare drop as DETACH, so
    // the session the user chose to close kept running headless. The client
    // now says TERMINATE again on a fresh call.
    testing::TempDir dir;
    const auto socket = dir.path() / "wedge.sock";
    WedgingSessionService service;
    grpc::ServerBuilder builder;
    builder.AddListeningPort(rpc::SocketTarget(socket), grpc::InsecureServerCredentials());
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    REQUIRE(server != nullptr);

    {
        minimal::client::SessionClient client(rpc::SocketTarget(socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        REQUIRE(stream->Attach("wedged-session").has_value());
        stream->Resume();
        stream->Detach(minimal::client::EndSessionMode::kTerminate);
    }

    const auto resent = service.later_first_events();
    REQUIRE(resent.size() == 1);
    CHECK(resent.front().session_id() == "wedged-session");
    REQUIRE(resent.front().has_end_session());
    CHECK(resent.front().end_session().mode() == v1::EndSession::TERMINATE);
    server->Shutdown();
}

namespace {

// A server that reads each stream's first event and finishes it OK at once:
// the stream a client then writes its EndSession into has already ended
// cleanly. Every first event is recorded.
class ClosingSessionService final : public v1::SessionService::Service {
public:
    grpc::Status OpenSession(
        grpc::ServerContext*,
        grpc::ServerReaderWriter<v1::ServerEvent, v1::ClientEvent>* stream) override {
        v1::ClientEvent first;
        if (!stream->Read(&first)) return grpc::Status::OK;
        std::lock_guard<std::mutex> lock(mutex_);
        first_events_.push_back(std::move(first));
        return grpc::Status::OK;
    }

    std::vector<v1::ClientEvent> first_events() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return first_events_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<v1::ClientEvent> first_events_;
};

}  // namespace

TEST_CASE("a TERMINATE never written is resent even when the call finished OK",
          "[session_service][S5]") {
    // The writer stops on a write error (or a stream already over) and still
    // half-closes cleanly, so the call can finish OK with the EndSession
    // unsent -- an OK status alone skipped the resend, downgrading the
    // terminate to a detach.
    testing::TempDir dir;
    const auto socket = dir.path() / "closing.sock";
    ClosingSessionService service;
    grpc::ServerBuilder builder;
    builder.AddListeningPort(rpc::SocketTarget(socket), grpc::InsecureServerCredentials());
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    REQUIRE(server != nullptr);

    {
        minimal::client::SessionClient client(rpc::SocketTarget(socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        std::promise<grpc::Status> closed;
        stream->SetOnClosed([&closed](const grpc::Status& status) { closed.set_value(status); });
        REQUIRE(stream->Attach("closed-session").has_value());
        stream->Resume();
        auto finished = closed.get_future();
        REQUIRE(finished.wait_for(5s) == std::future_status::ready);
        REQUIRE(finished.get().ok());   // the call ended cleanly...
        stream->Detach(minimal::client::EndSessionMode::kTerminate);
    }

    // ...yet its EndSession never went out on it: said again, on a fresh call.
    const auto firsts = service.first_events();
    REQUIRE(firsts.size() == 2);
    CHECK(firsts.front().has_attach());
    REQUIRE(firsts.back().has_end_session());
    CHECK(firsts.back().session_id() == "closed-session");
    CHECK(firsts.back().end_session().mode() == v1::EndSession::TERMINATE);
    server->Shutdown();
}

TEST_CASE("a stream's closed callback may drop the stream and throw: both contained",
          "[session_service][S5]") {
    // The reader ran on_closed_ in place, bare: a throw escaped the thread
    // (std::terminate), and a callback releasing the last reference ran
    // ~Stream -- destroying the very function still executing.
    testing::TempDir dir;
    const auto socket = dir.path() / "closed-cb.sock";
    ClosingSessionService service;
    grpc::ServerBuilder builder;
    builder.AddListeningPort(rpc::SocketTarget(socket), grpc::InsecureServerCredentials());
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    REQUIRE(server != nullptr);
    {
        minimal::client::SessionClient client(rpc::SocketTarget(socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        auto holder = std::make_shared<decltype(stream)>(stream);
        std::promise<void> ran;
        stream->SetOnClosed([holder, &ran](const grpc::Status&) {
            holder->reset();   // the last reference: ~Stream runs here
            ran.set_value();
            throw std::runtime_error("closed-callback boom");
        });
        REQUIRE(stream->Attach("closed-session").has_value());
        stream->Resume();
        stream.reset();
        auto done = ran.get_future();
        CHECK(done.wait_for(5s) == std::future_status::ready);
    }
    server->Shutdown();
}

TEST_CASE("a TERMINATE on a stream that never resumed is still delivered",
          "[session_service][S5]") {
    // Detach on a stream whose Resume() never ran cancels and reaps the call
    // directly -- and returned there, before the resend the graceful path
    // makes. The cancelled call never named the session, so "close anyway"
    // left it running.
    testing::TempDir dir;
    const auto socket = dir.path() / "never-resumed.sock";
    ClosingSessionService service;
    grpc::ServerBuilder builder;
    builder.AddListeningPort(rpc::SocketTarget(socket), grpc::InsecureServerCredentials());
    builder.RegisterService(&service);
    auto server = builder.BuildAndStart();
    REQUIRE(server != nullptr);

    {
        minimal::client::SessionClient client(rpc::SocketTarget(socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        REQUIRE(stream->Attach("idle-session").has_value());
        stream->Detach(minimal::client::EndSessionMode::kTerminate);
    }

    const auto firsts = service.first_events();
    REQUIRE_FALSE(firsts.empty());
    REQUIRE(firsts.back().has_end_session());
    CHECK(firsts.back().session_id() == "idle-session");
    CHECK(firsts.back().end_session().mode() == v1::EndSession::TERMINATE);
    for (const auto& first : firsts) CHECK_FALSE(first.has_attach());   // never named
    server->Shutdown();
}

TEST_CASE("a resume refused for its request leaves the open session running",
          "[session_service][S5]") {
    // Resume closes an open, detached, idle session before reopening it. It
    // used to close it BEFORE checking the request's signal selectors: a bad
    // one answered an error with the session already gone.
    ServiceFixture fixture;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    {
        minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        REQUIRE(stream->Attach(session_id).has_value());
        stream->Resume();
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (!session->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        REQUIRE(session->has_subscribers());
        stream->Detach();
    }
    REQUIRE(session->WaitForIdleForTesting(2s));

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(session_id);
    request.add_signals("no-such-channel");
    v1::CreateSessionResponse response;
    CHECK(fixture.stub->CreateSession(&context, request, &response).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK_FALSE(session->terminated());
    CHECK(fixture.sessions->Find(session_id) == session);
}

TEST_CASE("a resume naming a preset that does not resolve leaves the open session running",
          "[session_service][S5]") {
    // The release closed the open, detached, idle session before Create
    // resolved the requested preset: a refused resume left it closed.
    ServiceFixture fixture;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    {
        minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
        auto stream = client.MakeStream([](const v1::ServerEvent&) {});
        REQUIRE(stream->Attach(session_id).has_value());
        stream->Resume();
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!session->has_subscribers() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        REQUIRE(session->has_subscribers());
        stream->Detach();
    }
    REQUIRE(session->WaitForIdleForTesting(30s));

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(session_id);
    request.set_agent_preset("no-such-preset");
    v1::CreateSessionResponse response;
    CHECK(fixture.stub->CreateSession(&context, request, &response).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK_FALSE(session->terminated());
    CHECK(fixture.sessions->Find(session_id) == session);
}

TEST_CASE("the last client detaching brings the attached count to zero",
          "[session_service]") {
    // The idle-exit reaper's input: a server with nobody attached may exit.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hi")));
        v1::ServerEvent event;
        stream->Read(&event);
        (void)DrainAndFinish(stream);
    }

    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (fixture.service->attached_clients() != 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(fixture.service->attached_clients() == 0);
}

TEST_CASE("a client's presence holds the server for as long as the client lives",
          "[session_service][presence]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string target = rpc::SocketTarget(fixture.socket);
    const auto released = [&fixture] {
        return fixture.service->attached_clients() == 0 &&
               fixture.service->gate().in_flight() == 0;
    };
    {
        client::SessionClient client(target);
        REQUIRE(client.HoldServer(30s).ok());
        // An attached client and a call in flight: what the idle exit reads.
        CHECK(fixture.service->attached_clients() == 1);
        CHECK(fixture.service->gate().in_flight() == 1);
        CHECK(client.HoldServer(30s).error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    }
    // Gone with the client, without a heartbeat to wait out.
    REQUIRE(testing::WaitForDeadline(30s, released));

    // A server on its way out ends the holds it has, and refuses new ones
    // as draining -- the status a client answers by reaching the next one.
    client::SessionClient held(target);
    REQUIRE(held.HoldServer(30s).ok());
    fixture.service->gate().Close();
    REQUIRE(testing::WaitForDeadline(30s, released));
    client::SessionClient late(target);
    const auto refused = late.HoldServer(30s);
    CHECK(refused.error_code() == grpc::StatusCode::UNAVAILABLE);
    CHECK(refused.error_details() == common::kServerDrainingDetail);
}

TEST_CASE("a live plugin subscription ends when the gate closes",
          "[session_service][presence][regression]") {
    // Its wait loop watched only the sink and the client, so a subscription
    // left open held a stopping server for its whole shutdown grace.
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();
    std::atomic<bool> streaming{false}, ended{false}, give_up{false};
    std::thread subscriber([&] {
        minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
        (void)client.PluginSubscribe("fixture-endpoint", "ticks", "1000000",
                                     [&](const std::string&) {
                                         streaming = true;
                                         return !give_up.load();
                                     });
        ended = true;
    });
    REQUIRE(testing::WaitForDeadline(30s, [&] { return streaming.load(); }));
    fixture.service->gate().Close();
    const bool closed_it = testing::WaitForDeadline(30s, [&] { return ended.load(); });
    give_up = true;   // a failure still lets the thread go
    subscriber.join();
    CHECK(closed_it);
}

TEST_CASE("a plugin's push never waits on a subscriber that stopped reading",
          "[session_service][plugin_channel][regression]") {
    // Push wrote synchronously under the sink's mutex: a client that stopped
    // reading held the plugin's pushing thread (and End/Close beside it) for
    // as long. Pushes queue now, and a client past the bound loses its stream.
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();
    std::atomic<bool> release{false}, keep_reading{false}, ended{false};
    std::atomic<int> code{-1};
    std::thread subscriber([&] {
        minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
        grpc::Status status;
        (void)client.PluginSubscribe(
            "fixture-endpoint", "flood", "",
            [&](const std::string&) {
                // Stops reading until released; then reads the rest only
                // if the pusher stopped (a failure cancels, never hangs).
                while (!release.load()) std::this_thread::sleep_for(10ms);
                return keep_reading.load();
            },
            &status);
        code = static_cast<int>(status.error_code());
        ended = true;
    });
    minimal::client::SessionClient caller(rpc::SocketTarget(fixture.socket));
    const bool pusher_stopped = testing::WaitForDeadline(30s, [&] {
        const auto answer = caller.PluginCall("fixture-endpoint", "flood-ended", "");
        return answer.status.ok() && answer.payload == "true";
    });
    keep_reading = pusher_stopped;
    release = true;
    const bool stream_ended = testing::WaitForDeadline(30s, [&] { return ended.load(); });
    subscriber.join();
    CHECK(pusher_stopped);
    CHECK(stream_ended);
    CHECK(code.load() == static_cast<int>(grpc::StatusCode::RESOURCE_EXHAUSTED));
}

TEST_CASE("every RPC on the wire passes the gate first", "[session_service][presence]") {
    // The idle exit counts a call in flight only if its handler was admitted
    // by the gate, and a closed gate is how a client learns to reach the next
    // server -- so an RPC whose handler skips Admit() could be cut off by the
    // exit, or fail raw against an exiting server. Every rpc the .proto
    // declares is called against a closed gate, by name, with an empty
    // request: each must answer the draining refusal, before it reads the
    // request at all. A new RPC is covered without touching this test.
    ServiceFixture fixture;
    fixture.Start();
    fixture.service->gate().Close();

    std::ifstream proto_file(std::string(MINIMAL_PROTO_DIR) +
                             "/minimal/v1/session_service.proto");
    REQUIRE(proto_file.is_open());
    const std::string body((std::istreambuf_iterator<char>(proto_file)),
                           std::istreambuf_iterator<char>());
    static const std::regex rpc_re(R"re(\brpc\s+([A-Za-z_][A-Za-z0-9_]*)\s*\()re");
    std::vector<std::string> methods;
    for (std::sregex_iterator it(body.begin(), body.end(), rpc_re); it != std::sregex_iterator{};
         ++it) {
        methods.push_back((*it)[1].str());
    }
    REQUIRE(methods.size() > 20);  // the regex found the service, not a stray word

    const auto channel =
        grpc::CreateChannel(rpc::SocketTarget(fixture.socket), grpc::InsecureChannelCredentials());
    grpc::GenericStub stub(channel);
    for (const auto& method : methods) {
        CAPTURE(method);
        // A unary call by name reaches a streaming handler too: the request
        // is one (empty) message either way, and the refusal ends the call.
        grpc::ClientContext context;
        context.set_deadline(std::chrono::system_clock::now() + 30s);
        const grpc::Slice empty(std::string{});  // an empty message's encoding
        const grpc::ByteBuffer request(&empty, 1);
        grpc::ByteBuffer response;
        std::promise<grpc::Status> done;
        stub.UnaryCall(&context, "/minimal.v1.SessionService/" + method, grpc::StubOptions(),
                       &request, &response,
                       [&done](const grpc::Status& status) { done.set_value(status); });
        const auto status = done.get_future().get();
        CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
        CHECK(status.error_details() == common::kServerDrainingDetail);
    }
}

TEST_CASE("two sessions on one channel do not cross-talk", "[session_service]") {
    // One client multiplexes several sessions (tabs). Routing is by session_id,
    // and an event reaching the wrong tab would be a silent corruption.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("answer"));
    fixture.Start();

    const std::string first = fixture.CreateSession();
    const std::string second = fixture.CreateSession();
    REQUIRE(first != second);

    grpc::ClientContext context_a;
    auto stream_a = fixture.stub->OpenSession(&context_a);
    REQUIRE(stream_a->Write(ChatTurn(first, "hi")));

    grpc::ClientContext context_b;
    auto stream_b = fixture.stub->OpenSession(&context_b);
    REQUIRE(stream_b->Write(ChatTurn(second, "hi")));

    v1::ServerEvent event;
    REQUIRE(stream_a->Read(&event));
    CHECK(event.session_id() == first);
    REQUIRE(stream_b->Read(&event));
    CHECK(event.session_id() == second);

    (void)DrainAndFinish(stream_a);
    (void)DrainAndFinish(stream_b);
}

TEST_CASE("a deferred RPC answers UNIMPLEMENTED rather than hanging", "[session_service]") {
    // A client calling one of these gets a clear status. Silence would look
    // exactly like a server that is merely slow.
    // (SuggestPaths used to be in this test; it is implemented now -- see the
    // [mention] cases below. PluginCall is implemented too -- E5's generic
    // channel; with nothing registered under the requested name it answers
    // NOT_FOUND, and with no registry at all UNAVAILABLE.)
    ServiceFixture fixture;
    fixture.Start();

    {
        grpc::ClientContext context;
        v1::PluginCallRequest request;
        request.set_plugin_name("no-such-plugin");
        v1::PluginCallResponse response;
        CHECK(fixture.stub->PluginCall(&context, request, &response).error_code() ==
              grpc::StatusCode::NOT_FOUND);
    }
}

TEST_CASE("an unnamed session is named from its first user message",
          "[session_service][naming]") {
    // The interaction that would otherwise ship silently. SessionDatabase only
    // sets the default name while the name is still empty -- deliberately, so an
    // explicit one is never clobbered -- so a service that stamped a placeholder
    // would suppress default naming forever and every row in the picker would
    // read the same word. Nothing below the RPC layer can catch that: the
    // storage tests call CreateSession("") directly.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hello there"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();  // sends no name
    grpc::ClientContext open_context;
    auto stream = fixture.stub->OpenSession(&open_context);
    REQUIRE(stream->Write(ChatTurn(session_id, "summarize the build system")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    grpc::ClientContext context;
    v1::ListSessionsRequest request;
    request.set_include_all_dirs(true);
    v1::ListSessionsResponse response;
    REQUIRE(fixture.stub->ListSessions(&context, request, &response).ok());
    REQUIRE(response.sessions_size() == 1);
    CHECK(response.sessions(0).name() == "summarize the build system");
    CHECK(response.sessions(0).session_id() == session_id);
    CHECK(response.sessions(0).message_count() > 0);
    CHECK(response.sessions(0).launched_by_session_id().empty());
    CHECK(response.sessions(0).root_session_id().empty());
    CHECK(response.sessions(0).depth() == 0);
}

TEST_CASE("a turn is durable and pages back through GetMessages",
          "[session_service][scrollback]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("the answer"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext open_context;
    auto stream = fixture.stub->OpenSession(&open_context);
    REQUIRE(stream->Write(ChatTurn(session_id, "ask something")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    grpc::ClientContext context;
    v1::GetMessagesRequest request;
    request.set_session_id(session_id);
    v1::GetMessagesResponse response;
    REQUIRE(fixture.stub->GetMessages(&context, request, &response).ok());

    // Descending by seq: the newest message first, which is how scrollback pages.
    REQUIRE(response.messages_size() == 2);
    CHECK(response.messages(1).seq() == 0);
    CHECK(response.messages(0).seq() == 1);
    CHECK(response.messages(1).message().role() == v1::ROLE_USER);
    CHECK(response.messages(0).message().role() == v1::ROLE_ASSISTANT);
    CHECK_FALSE(response.has_more());
}

TEST_CASE("scrollback for an unknown session is NOT_FOUND, not an empty page",
          "[session_service][scrollback]") {
    // An empty page and a nonexistent session are different answers: one is a
    // brand-new tab, the other is a bug the client needs to see.
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext context;
    v1::GetMessagesRequest request;
    request.set_session_id("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    v1::GetMessagesResponse response;
    CHECK(fixture.stub->GetMessages(&context, request, &response).error_code() ==
          grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("SuggestPaths answers for the session's project root, relative paths only",
          "[session_service][mention]") {
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    std::filesystem::create_directories(fixture.dir / "work" / "src");
    { std::ofstream out(fixture.dir / "work" / "src" / "main.cpp"); out << "x"; }
    { std::ofstream out(fixture.dir / "work" / "README.md"); out << "y"; }

    grpc::ClientContext context;
    v1::SuggestPathsRequest request;
    request.set_session_id(session_id);
    request.set_prefix("");
    request.set_limit(50);
    v1::SuggestPathsResponse response;
    REQUIRE(fixture.stub->SuggestPaths(&context, request, &response).ok());

    // Sorted, relative to project_root, directories carrying the descending '/'.
    REQUIRE(response.paths_size() == 2);
    CHECK(response.paths(0) == "README.md");
    CHECK(response.paths(1) == "src/");
}

TEST_CASE("a throwing mention resolver answers INTERNAL, never escapes the handler",
          "[session_service][mention]") {
    // Regression (placement M39): the plugin-replaceable resolver was called
    // unguarded, unlike every other plugin boundary in the service, and an
    // exception leaving an RPC handler is UB.
    struct Throwing : agent::MentionResolver {
        std::vector<std::string> Suggest(std::string_view, const std::filesystem::path&,
                                         int) const override {
            throw std::runtime_error("resolver broke");
        }
    };
    ServiceFixture fixture;
    REQUIRE(fixture.mention_resolvers.TrySetOverride(std::make_shared<Throwing>()));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    v1::SuggestPathsRequest request;
    request.set_session_id(session_id);
    request.set_prefix("s");
    v1::SuggestPathsResponse response;
    const auto status = fixture.stub->SuggestPaths(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::INTERNAL);
    CHECK(response.paths_size() == 0);
}

TEST_CASE("SuggestPaths falls back to the stored row for a terminated session",
          "[session_service][mention]") {
    // Same rule as GetMessages: a terminated session still answers. A tab may
    // outlive the session object that backed it mid-keystroke.
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    fixture.sessions->Terminate(session_id);  // session object gone; row remains

    grpc::ClientContext context;
    v1::SuggestPathsRequest request;
    request.set_session_id(session_id);
    v1::SuggestPathsResponse response;
    REQUIRE(fixture.stub->SuggestPaths(&context, request, &response).ok());
    CHECK(response.paths_size() == 0);  // the (empty) work dir, not an error
}

TEST_CASE("SuggestPaths for an unknown session is NOT_FOUND, not an empty page",
          "[session_service][mention]") {
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext context;
    v1::SuggestPathsRequest request;
    request.set_session_id("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    v1::SuggestPathsResponse response;
    CHECK(fixture.stub->SuggestPaths(&context, request, &response).error_code() ==
          grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("SuggestPaths scopes to a bare project_root for a sessionless tab",
          "[session_service][mention]") {
    // A sessionless tab owns no session row until its first message; the
    // root scope is how '@' autocomplete stays alive on it.
    ServiceFixture fixture;
    fixture.Start();

    std::filesystem::create_directories(fixture.dir / "work" / "src");
    { std::ofstream out(fixture.dir / "work" / "README.md"); out << "y"; }

    grpc::ClientContext context;
    v1::SuggestPathsRequest request;
    request.set_project_root((fixture.dir / "work").string());
    request.set_prefix("");
    request.set_limit(50);
    v1::SuggestPathsResponse response;
    REQUIRE(fixture.stub->SuggestPaths(&context, request, &response).ok());

    REQUIRE(response.paths_size() == 2);
    CHECK(response.paths(0) == "README.md");
    CHECK(response.paths(1) == "src/");
}

TEST_CASE("SuggestPaths rejects an unknown project_root as NOT_FOUND, and "
          "ambiguous scopes as INVALID_ARGUMENT",
          "[session_service][mention]") {
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    // A root that is not a directory is NOT_FOUND -- the same honest answer
    // as an unknown session, not an empty page that reads as "no matches".
    {
        grpc::ClientContext context;
        v1::SuggestPathsRequest request;
        request.set_project_root((fixture.dir / "nope").string());
        v1::SuggestPathsResponse response;
        CHECK(fixture.stub->SuggestPaths(&context, request, &response).error_code() ==
              grpc::StatusCode::NOT_FOUND);
    }
    // Exactly one scope must be named: both is a malformed request.
    {
        grpc::ClientContext context;
        v1::SuggestPathsRequest request;
        request.set_session_id(session_id);
        request.set_project_root((fixture.dir / "work").string());
        v1::SuggestPathsResponse response;
        CHECK(fixture.stub->SuggestPaths(&context, request, &response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }
    // ... and so is neither.
    {
        grpc::ClientContext context;
        v1::SuggestPathsRequest request;
        v1::SuggestPathsResponse response;
        CHECK(fixture.stub->SuggestPaths(&context, request, &response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }
}

TEST_CASE("a turn with @-mentions persists the verbatim text plus framed blocks",
          "[session_service][mention]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("looked"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    { std::ofstream out(fixture.dir / "work" / "notes.md"); out << "file body"; }

    grpc::ClientContext open_context;
    auto stream = fixture.stub->OpenSession(&open_context);
    REQUIRE(stream->Write(ChatTurn(session_id, "see @notes.md")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    // The persisted user message IS the expanded one -- the transcript records
    // what the model saw. Blocks, not a rewritten single text: the original
    // sentence survives verbatim as its own block.
    grpc::ClientContext context;
    v1::GetMessagesRequest request;
    request.set_session_id(session_id);
    v1::GetMessagesResponse response;
    REQUIRE(fixture.stub->GetMessages(&context, request, &response).ok());
    REQUIRE(response.messages_size() == 2);
    const auto& user = response.messages(1);
    REQUIRE(user.message().role() == v1::ROLE_USER);
    REQUIRE(user.message().content_size() == 2);
    CHECK(user.message().content(0).text().text() == "see @notes.md");
    CHECK(user.message().content(1).text().text() ==
          "<file path=\"notes.md\">\nfile body\n</file>");
}

TEST_CASE("ListSessions without a project_root is refused rather than answered empty",
          "[session_service][scrollback]") {
    // Filtering on an empty project_root would match nothing and read like
    // "no sessions here" instead of like a caller that forgot a field.
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext context;
    v1::ListSessionsRequest request;  // neither project_root nor include_all_dirs
    v1::ListSessionsResponse response;
    CHECK(fixture.stub->ListSessions(&context, request, &response).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
}

TEST_CASE("ListSessions.is_live reflects the live registry, not the stored row",
          "[session_service][S5]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string live_id = fixture.CreateSession();
    const std::string dead_id = fixture.CreateSession();
    fixture.sessions->Terminate(dead_id);
    REQUIRE(fixture.sessions->Find(dead_id) == nullptr);
    REQUIRE(fixture.sessions->Find(live_id) != nullptr);

    grpc::ClientContext context;
    v1::ListSessionsRequest request;
    request.set_include_all_dirs(true);
    v1::ListSessionsResponse response;
    REQUIRE(fixture.stub->ListSessions(&context, request, &response).ok());

    bool saw_live = false, saw_dead = false;
    for (const auto& summary : response.sessions()) {
        if (summary.session_id() == live_id) {
            CHECK(summary.is_live());
            saw_live = true;
        } else if (summary.session_id() == dead_id) {
            CHECK_FALSE(summary.is_live());
            saw_dead = true;
        }
    }
    CHECK(saw_live);
    CHECK(saw_dead);
}

TEST_CASE("GetSession answers one stored row with registry liveness",
          "[session_service][S5]") {
    // The startup --resume probe's primitive: one id in, the row out, with the
    // same is_live answer ListSessions gives -- the caller's attach-vs-resume
    // decision reads it. A child session's row answers normally (its launch
    // link, root and depth set); that passthrough is the store layer's
    // ToProto, covered there.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string live_id = fixture.CreateSession();
    const std::string dead_id = fixture.CreateSession();
    fixture.sessions->Terminate(dead_id);

    grpc::ClientContext live_context;
    v1::GetSessionRequest live_request;
    live_request.set_session_id(live_id);
    v1::SessionSummary live_summary;
    REQUIRE(fixture.stub->GetSession(&live_context, live_request, &live_summary).ok());
    CHECK(live_summary.session_id() == live_id);
    CHECK(live_summary.is_live());

    grpc::ClientContext dead_context;
    v1::GetSessionRequest dead_request;
    dead_request.set_session_id(dead_id);
    v1::SessionSummary dead_summary;
    REQUIRE(fixture.stub->GetSession(&dead_context, dead_request, &dead_summary).ok());
    CHECK_FALSE(dead_summary.is_live());
}

TEST_CASE("GetSession refuses unknown and empty ids", "[session_service][S5]") {
    ServiceFixture fixture;
    fixture.Start();

    grpc::ClientContext unknown_context;
    v1::GetSessionRequest unknown_request;
    unknown_request.set_session_id("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    v1::SessionSummary unknown_summary;
    CHECK(fixture.stub->GetSession(&unknown_context, unknown_request, &unknown_summary)
              .error_code() == grpc::StatusCode::NOT_FOUND);

    grpc::ClientContext empty_context;
    v1::GetSessionRequest empty_request;  // no session_id
    v1::SessionSummary empty_summary;
    CHECK(fixture.stub->GetSession(&empty_context, empty_request, &empty_summary)
              .error_code() == grpc::StatusCode::INVALID_ARGUMENT);
}

TEST_CASE("a failed CreateSession leaves no session row behind",
          "[session_service][naming]") {
    // The database mints the id, so its row exists before the Session does. If
    // constructing the Session then fails, that row has to go -- otherwise every
    // preset typo leaves a message-less session in the picker permanently.
    ServiceFixture fixture;
    fixture.Start();

    {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_agent_preset("nonexistent");
        request.set_project_root("/tmp");
        v1::CreateSessionResponse response;
        CHECK(fixture.stub->CreateSession(&context, request, &response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }

    grpc::ClientContext context;
    v1::ListSessionsRequest request;
    request.set_include_all_dirs(true);
    v1::ListSessionsResponse response;
    REQUIRE(fixture.stub->ListSessions(&context, request, &response).ok());
    CHECK(response.sessions_size() == 0);
}

TEST_CASE("a half-open stream cannot block shutdown past the grace deadline",
          "[session_service][invariant]") {
    // THE DEADLINE on shutdown: an unbounded graceful shutdown let a half-open
    // stream -- a client whose process died without closing its socket --
    // block Server::Wait() and therefore process exit indefinitely. In-flight
    // RPCs get the grace window; past it they are cancelled. The production
    // grace is 30 s; this server's is short enough to assert on.
    //
    // The server is the fixture's own, set up with that grace. A second
    // rpc::Server over the same service once stood in for it, after shutting
    // the first one down -- but the call gate is the SERVICE's, and that
    // shutdown had closed it for good: the stream below was refused as
    // draining, and the test passed only while the refusal lost the race
    // with the client's first Write.
    ServiceFixture fixture;
    fixture.shutdown_grace = std::chrono::seconds{1};
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();
    REQUIRE(stream->Write(naming));
    // Attached: the handler is admitted and parks in Read() for good.
    REQUIRE(testing::WaitForDeadline(60s, [&fixture] {
        return fixture.service->attached_clients() == 1;
    }));
    REQUIRE(fixture.service->gate().in_flight() >= 1);

    // Wait() runs on a thread joined before the fixture tears the server
    // down -- detached, a regression would destroy the server under it. A
    // shutdown that does not end on its own is ended by the client's cancel
    // instead, and the test fails on `returned`, not with a hang.
    std::promise<void> waited_promise;
    const std::future<void> waited = waited_promise.get_future();
    std::thread waiter([&fixture, &waited_promise] {
        fixture.server->Wait();
        waited_promise.set_value();
    });
    struct CancelAndJoin {
        grpc::ClientContext& context;
        std::thread& waiter;
        ~CancelAndJoin() {
            context.TryCancel();
            waiter.join();
        }
    } cancel_and_join{context, waiter};
    CHECK(waited.wait_for(100ms) == std::future_status::timeout);  // still serving

    fixture.server->RequestShutdown();
    // Graceful alone would wait for the open stream; the deadline cancels it.
    const bool returned = waited.wait_for(30s) == std::future_status::ready;
    CHECK(returned);
    if (returned) (void)DrainAndFinish(stream);
}

TEST_CASE("a command invocation is answered while the subsystem is missing",
          "[session_service]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);

    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-1");
    invocation.mutable_command()->set_name("compact");
    REQUIRE(stream->Write(invocation));

    v1::ServerEvent event;
    bool answered = false;
    while (stream->Read(&event)) {
        if (event.has_command_result()) {
            CHECK(event.command_result().request_id() == "cmd-1");
            CHECK(event.command_result().status() == v1::COMMAND_STATUS_ERROR);
            answered = true;
            break;
        }
    }
    (void)DrainAndFinish(stream);
    CHECK(answered);
}

TEST_CASE("ListCommands carries name, summary, usage, kind, display and runs_beside_turn",
          "[session_service][e5]") {
    // The enumeration RPC EXTENSIBILITY.md 4.3 ruled into existence: without it
    // plugin commands are invisible to /-autocomplete. Kind is derived from the
    // command's TYPE, not a flag -- the same rule the busy-check runs on.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<OpenViewCommand>());
    fixture.commands.Register(std::make_unique<SilentOkCommand>());
    fixture.commands.Register(std::make_unique<InterpolatingShorthand>());
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    grpc::ClientContext context;
    v1::ListCommandsResponse response;
    REQUIRE(fixture.stub->ListCommands(&context, v1::ListCommandsRequest{}, &response).ok());

    std::map<std::string, const v1::CommandInfo*> by_name;
    for (const auto& info : response.commands()) by_name[info.name()] = &info;
    REQUIRE(by_name.count("openview") == 1);
    REQUIRE(by_name.count("quietok") == 1);
    REQUIRE(by_name.count("review") == 1);

    CHECK(by_name["openview"]->kind() == v1::COMMAND_KIND_HARNESS);
    CHECK(by_name["openview"]->runs_beside_turn());

    CHECK(by_name["review"]->kind() == v1::COMMAND_KIND_PROMPT_SHORTHAND);
    CHECK_FALSE(by_name["review"]->runs_beside_turn());

    CHECK(by_name["openview"]->summary() == "opens a view");
}

TEST_CASE("a replaceable command set is listed and dispatched as it is now",
          "[session_service][commands][replaceable]") {
    // commands-md's global files, rescanned at another session's start: the
    // listing and the stream's precheck read the set in memory, and follow
    // a replace without a restart.
    ServiceFixture fixture;
    auto& set = fixture.commands.OpenReplaceable("commands-md");
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    const auto listed = [&fixture] {
        grpc::ClientContext context;
        v1::ListCommandsResponse response;
        REQUIRE(fixture.stub->ListCommands(&context, v1::ListCommandsRequest{}, &response).ok());
        return std::any_of(response.commands().begin(), response.commands().end(),
                           [](const v1::CommandInfo& info) { return info.name() == "openview"; });
    };
    CHECK_FALSE(listed());

    std::vector<std::unique_ptr<commands::Command>> added;
    added.push_back(std::make_unique<OpenViewCommand>());
    (void)set.Replace(std::move(added));
    CHECK(listed());

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    const auto view = RunCommand(stream, session_id, "openview");
    REQUIRE(view.has_value());
    CHECK(view->status() == v1::COMMAND_STATUS_OK);
    CHECK(view->display() == v1::COMMAND_DISPLAY_VIEW);

    (void)set.Replace({});
    CHECK_FALSE(listed());
    const auto gone = RunCommand(stream, session_id, "openview");
    REQUIRE(gone.has_value());
    CHECK(gone->status() == v1::COMMAND_STATUS_ERROR);

    (void)DrainAndFinish(stream);
}

TEST_CASE("a CommandResult carries its display mode, and an error degrades to the status line",
          "[session_service][e5]") {
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<OpenViewCommand>());
    fixture.commands.Register(std::make_unique<FailingViewCommand>());
    fixture.commands.Register(std::make_unique<SilentOkCommand>());
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);

    const auto view = RunCommand(stream, session_id, "openview");
    REQUIRE(view.has_value());
    CHECK(view->status() == v1::COMMAND_STATUS_OK);
    CHECK(view->display() == v1::COMMAND_DISPLAY_VIEW);
    CHECK(view->view_hint() == "sessions");

    const auto silent = RunCommand(stream, session_id, "quietok");
    REQUIRE(silent.has_value());
    CHECK(silent->display() == v1::COMMAND_DISPLAY_SILENT);
    CHECK(silent->view_hint().empty());

    const auto failed = RunCommand(stream, session_id, "brokenview");
    REQUIRE(failed.has_value());
    CHECK(failed->status() == v1::COMMAND_STATUS_ERROR);
    // Downgraded: errors belong on the notice line even when the command that
    // failed normally opens a view (dispatcher rule, EXTENSIBILITY 4.4).
    CHECK(failed->display() == v1::COMMAND_DISPLAY_STATUS);
    CHECK(failed->view_hint().empty());

    stream->WritesDone();
    v1::ServerEvent discarded;
    while (stream->Read(&discarded)) {
    }
    (void)stream->Finish();
}

TEST_CASE("a prompt shorthand submits exactly the interpolated turn, and a command result "
          "never lands in the store",
          "[session_service][e5][invariant]") {
    // The invariant that makes the taxonomy honest (EXTENSIBILITY 4.4): the
    // ONLY way a command's content reaches the model is a shorthand's submitted
    // turn. Nothing any command answers is appended to history, so a transcript
    // after /review holds exactly two rows -- the interpolated user turn and
    // the model's reply to it.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<OpenViewCommand>());
    fixture.commands.Register(std::make_unique<InterpolatingShorthand>());
    fixture.Script(testing::TextResponse("the review, as a real turn reply"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);

    const auto view = RunCommand(stream, session_id, "openview");
    REQUIRE(view.has_value());
    CHECK(view->status() == v1::COMMAND_STATUS_OK);
    // An ordinary HarnessCommand's Ok result never means a turn was queued --
    // the headless client's stay-attached-and-keep-reading path (Fix 6)
    // must only trigger for a PromptShorthandCommand.
    CHECK_FALSE(view->submitted_turn());

    const auto review = RunCommand(stream, session_id, "review", {"the", "login", "flow"});
    REQUIRE(review.has_value());
    CHECK(review->status() == v1::COMMAND_STATUS_OK);
    // The signal the headless client's command branch keys on to stay
    // attached instead of exiting the moment this CommandResult arrives: an
    // Ok result from a PromptShorthandCommand always means the turn it just
    // queued is still running (command_dispatcher.cpp's ExecuteAndShape
    // derives this from dynamic_cast<PromptShorthandCommand*>, never trusted
    // from the command itself).
    CHECK(review->submitted_turn());

    // The submitted turn runs after the command; wait for it to finish before
    // reading the transcript.
    REQUIRE(WaitForTurnCompleted(*stream));
    stream->WritesDone();
    v1::ServerEvent discarded;
    while (stream->Read(&discarded)) {
    }
    (void)stream->Finish();

    const auto page = fixture.db->GetMessagesPage(session_id, std::nullopt, 50);
    REQUIRE(page.messages.size() == 2);
    // Descending by seq: [1] is the model's reply, [0] the submitted turn.
    CHECK(page.messages[1].message.role == llm::Role::User);
    CHECK(page.messages[1].message.content.size() == 1);
    CHECK(std::get<llm::TextBlock>(page.messages[1].message.content[0]).text ==
          "review note: the login flow");
    CHECK(page.messages[0].message.role == llm::Role::Assistant);
}

TEST_CASE("DeleteSession is refused while the session is open, works after close",
          "[session_service][e5]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();  // attach only: the deletion guard is about the stream
    REQUIRE(stream->Write(naming));
    v1::ServerEvent attached;
    REQUIRE(stream->Read(&attached));  // the attach-time SessionMetadataEvent

    v1::DeleteSessionRequest del;
    del.set_session_id(session_id);
    {
        grpc::ClientContext ctx;
        v1::DeleteSessionResponse response;
        const auto status = fixture.stub->DeleteSession(&ctx, del, &response);
        CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    }

    // Empty and unknown ids answer INVALID_ARGUMENT / NOT_FOUND, not OK.
    {
        grpc::ClientContext ctx;
        v1::DeleteSessionResponse response;
        v1::DeleteSessionRequest empty;
        CHECK(fixture.stub->DeleteSession(&ctx, empty, &response).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }
    {
        grpc::ClientContext ctx;
        v1::DeleteSessionResponse response;
        v1::DeleteSessionRequest ghost;
        ghost.set_session_id("no-such-session");
        CHECK(fixture.stub->DeleteSession(&ctx, ghost, &response).error_code() ==
              grpc::StatusCode::NOT_FOUND);
    }

    // S5.2: closing the stream only detaches, so the row stays undeletable
    // until the session is actually gone -- send an explicit TERMINATE first.
    // Once it is, the row is deletable and the delete cascades to messages
    // (the store-level guarantee the session_store tests cover -- here we
    // assert the RPC wiring only).
    REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
    (void)DrainAndFinish(stream);
    {
        grpc::ClientContext ctx;
        v1::DeleteSessionResponse response;
        REQUIRE(fixture.stub->DeleteSession(&ctx, del, &response).ok());

        grpc::ClientContext again;
        v1::DeleteSessionResponse response2;
        CHECK(fixture.stub->DeleteSession(&again, del, &response2).error_code() ==
              grpc::StatusCode::NOT_FOUND);
    }
}

TEST_CASE("a delete waits out the bookkeeping of a turn whose end already went out",
          "[session_service][delete][regression]") {
    // The worker tells the clients a turn is over (TurnCompletedEvent) and
    // then does the turn's bookkeeping. `minimal run` deletes the empty
    // session its refused prompt left the moment it hears the end, and the
    // delete was refused as "still working" whenever it landed in that
    // bookkeeping (a CI flake of the headless discard). The bookkeeping is
    // held open here, in the seeded turn's completion hook.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    // Shared with the hook, which the fixture's teardown may fire after these
    // locals are gone; released on every way out, so that teardown never
    // joins a worker parked in it.
    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    struct ReleaseOnExit {
        std::promise<void> promise;
        bool done = false;
        void Release() {
            if (!std::exchange(done, true)) promise.set_value();
        }
        ~ReleaseOnExit() { Release(); }
    } release;
    auto released = release.promise.get_future().share();
    const auto row = fixture.db->CreateSession("", (fixture.dir / "work").string(), "main");
    agent::SessionParams params;
    params.session_id = row.session_id;
    params.agent_preset = "main";
    params.project_root = fixture.dir / "work";
    params.on_turn_finished = [entered, released](const agent::TurnResult&) {
        entered->set_value();
        released.wait();
    };
    const auto session = fixture.sessions->Create(std::move(params));

    // Once attached, then detached: what a finished run leaves.
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        v1::ClientEvent naming;
        naming.set_session_id(row.session_id);
        naming.mutable_attach();
        REQUIRE(stream->Write(naming));
        v1::ServerEvent attached;
        REQUIRE(stream->Read(&attached));
        (void)DrainAndFinish(stream);
    }
    REQUIRE(session->SubmitSeededTurn("the task", "the-launcher"));
    REQUIRE(entered_future.wait_for(5s) == std::future_status::ready);

    auto deleted = std::async(std::launch::async, [&] {
        grpc::ClientContext context;
        v1::DeleteSessionRequest request;
        request.set_session_id(row.session_id);
        v1::DeleteSessionResponse response;
        return fixture.stub->DeleteSession(&context, request, &response);
    });
    // Refused at once before the fix. Now it cannot return before the
    // release, however long this pause: the hook holds the bookkeeping, so
    // the delete is still waiting when the pause ends.
    CHECK(deleted.wait_for(200ms) == std::future_status::timeout);
    release.Release();
    const auto status = deleted.get();
    INFO(status.error_message());
    CHECK(status.ok());
    CHECK_FALSE(fixture.db->GetSession(row.session_id).has_value());
}

TEST_CASE("a fresh stream opens with a SessionMetadataEvent carrying the status-bar fields",
          "[session_service][e5]") {
    ServiceFixture fixture;
    // A real window on the model: the `max` half of the status bar's {tokens}
    // resolves from the same place compaction's strategies do.
    fixture.Write(
        "providers.json",
        nlohmann::json{{"providers",
                        {{"main",
                          {{"backend", "fake"},
                           {"url", "http://localhost/v1"},
                           {"models",
                            {{"test-model", {{"context_window_tokens", 48000}}}}}}}}}}
            .dump());
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();
    REQUIRE(stream->Write(naming));

    v1::ServerEvent event;
    REQUIRE(stream->Read(&event));
    REQUIRE(event.has_session_metadata());
    const auto& metadata = event.session_metadata();
    CHECK(metadata.session_id() == session_id);
    CHECK(metadata.agent_preset() == "main");
    CHECK(metadata.model() == "main/test-model");
    CHECK(metadata.permission_mode() == "normal");
    CHECK(metadata.context_window_tokens() == 48000);
    // A NEW session is unnamed here: the free default name is minted by the
    // store's append transaction, not by creation. The name arrives as its own
    // metadata event after the first turn (tested below).

    // One emission per attach: attaching again is refused anyway, but the
    // second event would double the label refresh work. Assert the count is
    // exactly one by sending a turn and reading the terminator.
    REQUIRE(stream->Write(ChatTurn(session_id, "name me")));
    bool saw_turn_completed = false;
    std::optional<v1::SessionMetadataEvent> name_event;
    v1::ServerEvent next;
    while (stream->Read(&next)) {
        if (next.has_session_metadata()) {
            // A metadata event carrying the free default name. It must ride
            // BEFORE the turn terminator: TurnCompletedEvent is the
            // end-of-turn signal and a client may half-close on it -- anything
            // pushed after it wedges the client's drain-before-Finish.
            name_event = next.session_metadata();
            CHECK_FALSE(saw_turn_completed);
        }
        if (next.has_turn_completed()) {
            saw_turn_completed = true;
            break;
        }
    }
    REQUIRE(saw_turn_completed);
    REQUIRE(name_event.has_value());
    CHECK(name_event->name() == "name me");

    stream->WritesDone();
    v1::ServerEvent rest;
    while (stream->Read(&rest)) {
    }
    (void)stream->Finish();
}

TEST_CASE("the generic plugin channel dispatches PluginCall to the named endpoint",
          "[session_service][e5]") {
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();

    // The client half: SessionClient's PluginCall wrapper, driven through a
    // real channel -- the exact call a client plugin's ClientApi makes.
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));

    const auto ping = client.PluginCall("fixture-endpoint", "ping", "1");
    REQUIRE(ping.status.ok());
    CHECK(ping.payload == "{\"pong\":1}");

    // Payloads are plugin-owned JSON; core transports, never interprets.
    const auto echo = client.PluginCall("fixture-endpoint", "echo.hello", "x");
    REQUIRE(echo.status.ok());
    CHECK(echo.payload == "x/hello");

    // An unknown pair is NOT_FOUND, not an empty answer.
    const auto ghost = client.PluginCall("no-such-plugin", "ping", "1");
    CHECK(ghost.status.error_code() == grpc::StatusCode::NOT_FOUND);

    // An endpoint THROW is contained: INTERNAL naming the failure, and the
    // service lives on (the next call answers normally).
    const auto boom = client.PluginCall("fixture-endpoint", "boom", "");
    CHECK(boom.status.error_code() == grpc::StatusCode::INTERNAL);
    // A PluginRefusal is an answer, not a fault: its reason alone.
    const auto refused = client.PluginCall("fixture-endpoint", "refuse", "no such thing");
    CHECK(refused.status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(refused.status.error_message() == "no such thing");
    const auto after = client.PluginCall("fixture-endpoint", "ping", "2");
    REQUIRE(after.status.ok());
    CHECK(after.payload == "{\"pong\":2}");
}

TEST_CASE("the generic plugin channel streams PluginSubscribe payloads",
          "[session_service][e5]") {
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();

    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));

    // The endpoint pushes ticks from its own thread; the wrapper delivers
    // them in order on the calling thread. The SUBSCRIBER owns the lifetime:
    // returning false cancels the call (TryCancel) -- here after the first
    // three payloads.
    std::vector<std::string> seen;
    const auto outcome = client.PluginSubscribe(
        "fixture-endpoint", "ticks", "99",
        [&](const std::string& payload) {
            seen.push_back(payload);
            return seen.size() < 3;
        });
    CHECK(outcome == minimal::client::SubscribeOutcome::kCancelled);
    REQUIRE(seen.size() == 3);
    CHECK(seen[0] == "tick-0");
    CHECK(seen[1] == "tick-1");
    CHECK(seen[2] == "tick-2");

    // An unknown method is refused before any payload: kError, not a silent
    // false that a subscriber could misread as its own cancellation.
    grpc::Status refused_status;
    CHECK(client.PluginSubscribe("fixture-endpoint", "no-such-method", "", {},
                                 &refused_status) ==
          minimal::client::SubscribeOutcome::kError);
    CHECK_FALSE(refused_status.ok());

    // Refused with a reason: the reason alone reaches the subscriber.
    grpc::Status reason_status;
    CHECK(client.PluginSubscribe("fixture-endpoint", "refuse", "session gone", {},
                                 &reason_status) == minimal::client::SubscribeOutcome::kError);
    CHECK(reason_status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(reason_status.error_message() == "session gone");

    // A producer that ends its stream (PluginSubscriptionSink::End): the
    // subscriber sees a clean end after the payload, not a cancel or error.
    std::vector<std::string> once;
    CHECK(client.PluginSubscribe("fixture-endpoint", "once", "last",
                                 [&](const std::string& payload) {
                                     once.push_back(payload);
                                     return true;
                                 }) == minimal::client::SubscribeOutcome::kEnded);
    CHECK(once == std::vector<std::string>{"last"});

    // Regression (wire M23): a plugin that kept the sink and then refused got
    // it back OPEN -- every other exit closed it by hand, this one did not --
    // so a later Push wrote through the finished call's destroyed writer.
    grpc::Status kept_status;
    CHECK(client.PluginSubscribe("fixture-endpoint", "keep-refuse", "", {}, &kept_status) ==
          minimal::client::SubscribeOutcome::kError);
    CHECK(kept_status.error_code() == grpc::StatusCode::NOT_FOUND);
    const auto kept = client.PluginCall("fixture-endpoint", "kept-closed", "");
    REQUIRE(kept.status.ok());
    CHECK(kept.payload == "true");
}

TEST_CASE("a PluginSubscribe call outliving SessionClient's destruction doesn't use a "
          "freed channel",
          "[session_service][e5]") {
    // A subscription is designed to run for a plugin's whole lifetime, on
    // the plugin's own thread, with no deadline -- ~SessionClient's
    // CancelSubscriptions only REQUESTS cancellation and returns
    // immediately; it does not wait for this call to actually finish.
    // Before the fix, PluginSubscribe used this->stub_/this->channel_, so a
    // subscriber still inside Read()/Finish() when SessionClient's members
    // were destroyed dereferenced freed memory through gRPC's completion
    // queue. Meaningful primarily under ASan.
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();

    auto client =
        std::make_unique<minimal::client::SessionClient>(rpc::SocketTarget(fixture.socket));

    std::atomic<int> seen{0};
    std::atomic<bool> subscriber_done{false};
    std::thread subscriber([&] {
        client->PluginSubscribe("fixture-endpoint", "ticks", "10000",
                                [&](const std::string&) {
                                    ++seen;
                                    return true;   // never stops on its own
                                });
        subscriber_done = true;
    });

    // Let the subscription actually start receiving before destroying the
    // client out from under it. CHECK, not REQUIRE: the reset below is what
    // ends the subscription, so the join stays bounded on the failure path.
    CHECK(testing::WaitForDeadline(std::chrono::seconds(30), [&seen] { return seen.load() != 0; }));

    client.reset();   // ~SessionClient: CancelSubscriptions(), then destroys channel_/stub_
    // The subscriber's OWN local channel/stub copy (the fix) keeps it alive
    // independent of `client` -- it must finish cleanly rather than hang or
    // crash.
    subscriber.join();
    CHECK(subscriber_done.load());
}

TEST_CASE("a plugin subscription the client cancels at quit is not logged as an error",
          "[session_service][e5]") {
    // Quit's sweep (CancelSubscriptions) ends every subscription CANCELLED:
    // a warning per plugin stream, on every quit, for nothing that went
    // wrong. A refusal still is one.
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();
    auto client =
        std::make_unique<minimal::client::SessionClient>(rpc::SocketTarget(fixture.socket));
    const auto api = minimal::client::plugins::MakeHostClientApi(client.get());
    minimal::testing::LogCapture log;
    CHECK(api->PluginSubscribe("fixture-endpoint", "keep-refuse", "", {}) ==
          minimal::client::SubscribeOutcome::kError);
    CHECK(log.Count("ended in error") == 1);

    std::atomic<int> seen{0};
    std::atomic<minimal::client::SubscribeOutcome> outcome{
        minimal::client::SubscribeOutcome::kEnded};
    std::thread subscriber([&] {
        outcome = api->PluginSubscribe("fixture-endpoint", "ticks", "10000",
                                       [&](const std::string&) {
                                           ++seen;
                                           return true;
                                       });
    });
    CHECK(testing::WaitForDeadline(std::chrono::seconds(30), [&seen] { return seen.load() != 0; }));
    client->CancelSubscriptions();
    subscriber.join();
    // The contract: a stop on this side, as a subscribe made after the sweep
    // answers -- not an error to retry (it was kError with CANCELLED).
    CHECK(outcome.load() == minimal::client::SubscribeOutcome::kCancelled);
    CHECK(log.Count("ended in error") == 1);   // the refusal's alone
}

TEST_CASE("a throwing PluginSubscribe callback leaves no context registered for the teardown sweep",
          "[session_service][e5]") {
    // `&context` sits in the subscription registry while the call runs; a
    // throwing on_payload unwound past the erase, so the registry kept a
    // pointer to a dead stack frame and ~SessionClient's cancel sweep called
    // TryCancel on it. Meaningful primarily under ASan.
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();

    auto client =
        std::make_unique<minimal::client::SessionClient>(rpc::SocketTarget(fixture.socket));
    CHECK_THROWS_AS(client->PluginSubscribe("fixture-endpoint", "ticks", "99",
                                            [](const std::string&) -> bool {
                                                throw std::runtime_error("subscriber bug");
                                            }),
                    std::runtime_error);
    // Clobber the dead frame, then sweep: a registered dangling context would
    // be dereferenced here.
    std::vector<char> scribble(64 * 1024, '\x5a');
    REQUIRE(scribble.back() == '\x5a');
    client.reset();
    SUCCEED();
}

TEST_CASE("PluginSubscribe after CancelSubscriptions is refused immediately, not left "
          "uncancelled",
          "[session_service][e5]") {
    // CancelSubscriptions used to be a one-time sweep, not a latch: a
    // subscribe call landing AFTER it ran got a fresh, uncancelled context
    // with no deadline -- nothing would ever cancel it, hanging whoever
    // joins that call's thread at quit (a plugin's own retry-on-error is
    // the realistic trigger).
    ServiceFixture fixture;
    fixture.LoadEndpointPlugin();
    fixture.Start();

    // shared_ptr, not a local: a hang is the failure mode under test, so
    // this runs on a DETACHED thread (deadline.hpp) that must own every
    // object it touches -- a reference into this test's stack would crash
    // on top of the failure if the wait below ever times out.
    auto client =
        std::make_shared<minimal::client::SessionClient>(rpc::SocketTarget(fixture.socket));
    client->CancelSubscriptions();

    auto result = minimal::testing::RunInBackground([client] {
        return client->PluginSubscribe("fixture-endpoint", "ticks", "10000",
                                       [](const std::string&) { return true; });
    });
    REQUIRE(result.WaitFor(std::chrono::seconds(2)));
    CHECK(result.Get() == minimal::client::SubscribeOutcome::kCancelled);
}

TEST_CASE("ListModels lists static refs cold and discovered refs after refresh",
          "[session_service][models]") {
    ServiceFixture fixture;
    // A discover-entry the config never names models for.
    fixture.Write("providers.json",
                  R"({"providers":{"main":{"backend":"fake","url":"http://localhost/v1",
                      "models":{"test-model":{}}},
                     "disc":{"backend":"fake","url":"http://disc/v1","discover":true}}})");
    fixture.Start();
    fixture.catalog->SetDiscoveryHook([](const std::string&, const llm::ProviderConfig&) {
        return config::DiscoveryOutcome{
            /*catalog_present=*/true, /*ok=*/true, {},
            {llm::DiscoveredModel{"discovered-model", 12345, nlohmann::json::object(),
                                  std::nullopt}}};
    });

    // Cold, the discover-entry contributes nothing (a listing never triggers
    // the lazy fetch).
    {
        minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
        const auto result = client.ListModels({});
        REQUIRE(result.status.ok());
        REQUIRE(result.response.models().size() == 1);
        CHECK(result.response.models(0).ref() == "main/test-model");
    }

    // refresh_discovery fetches NOW; the discovered model joins the listing
    // with its context window, and a later bare listing serves it from cache.
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    {
        minimal::client::SessionClient::ListModelsOptions opts;
        opts.refresh_discovery = true;
        const auto result = client.ListModels(opts);
        REQUIRE(result.status.ok());
        REQUIRE(result.response.models().size() == 2);
        // Refs are sorted ascending: "disc/..." before "main/...".
        CHECK(result.response.models(0).ref() == "disc/discovered-model");
        CHECK(result.response.models(0).context_window_tokens() == 12345);
        CHECK(result.response.models(1).ref() == "main/test-model");
    }
    {
        const auto warm = client.ListModels({});
        REQUIRE(warm.status.ok());
        CHECK(warm.response.models().size() == 2);
    }
}

TEST_CASE("a client plugin lists the server's models through ClientApi",
          "[session_service][models][client_plugins]") {
    ServiceFixture fixture;
    fixture.Start();
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    const auto api = minimal::client::plugins::MakeHostClientApi(&client);
    std::string error;
    const auto models = api->ListModels(/*refresh_discovery=*/false, &error);
    REQUIRE(models.has_value());
    CHECK(error.empty());
    REQUIRE(models->models().size() == 1);
    CHECK(models->models(0).ref() == "main/test-model");

    // No server: nullopt, and a reason to show.
    const auto offline = minimal::client::plugins::MakeHostClientApi(nullptr);
    CHECK_FALSE(offline->ListModels(false, &error).has_value());
    CHECK(error == "not connected to a server");
    CHECK_FALSE(offline->ListModels(false, nullptr).has_value());  // error is optional
}

TEST_CASE("a second client on the same session is served the same events",
          "[session_service][invariant]") {
    // S5 FLIPS THE OLD INVARIANT. The outbound side is a broadcaster with one
    // drop-oldest queue per attached stream (event_broadcaster.hpp), so a
    // second stream is SERVED, not refused -- that is the seam multi-client
    // attach (a web UI beside the TUI) rides on. The old single-consumer
    // design would have split the event stream between two writers draining
    // one queue; Deliver copies per subscriber instead, so both streams see
    // the same payloads in the same order.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    // Attach #1 must COMPLETE before #2 is even written. The broadcaster's
    // Subscribe() decides resync-vs-direct-metadata by ever_subscribed_
    // (event_broadcaster.cpp), and gRPC orders two independent streams'
    // handlers neither way -- without this read, the second stream could win
    // the race, attach first, and take the first-subscriber path: a
    // wrong-order test failure, not a server one (observed ~1 run in 8).
    // The metadata arriving proves the subscription is registered.
    grpc::ClientContext first_context;
    auto first = fixture.stub->OpenSession(&first_context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();
    v1::ServerEvent event;
    REQUIRE(first->Write(naming));
    REQUIRE(first->Read(&event));
    REQUIRE(event.has_session_metadata());

    grpc::ClientContext second_context;
    auto second = fixture.stub->OpenSession(&second_context);
    REQUIRE(second->Write(naming));

    // The attach-time delivery notices: the first subscriber took its
    // metadata above; the LATE one is told to resync first (it missed
    // everything the first subscriber's stream took -- at minimum the
    // transcript) and gets its metadata after.
    REQUIRE(second->Read(&event));
    REQUIRE(event.has_resync_required());
    REQUIRE(event.resync_required().reason() == "late_attach");
    REQUIRE(second->Read(&event));
    REQUIRE(event.has_session_metadata());

    // A turn submitted on the FIRST stream is visible on BOTH, in the same
    // payload order, ending in turn_completed on each.
    REQUIRE(first->Write(ChatTurn(session_id, "hello")));
    const auto first_payloads = ReadUntilTurnCompleted(*first);
    const auto second_payloads = ReadUntilTurnCompleted(*second);
    REQUIRE_FALSE(first_payloads.empty());
    REQUIRE(first_payloads == second_payloads);
    CHECK(first_payloads.back() == v1::ServerEvent::kTurnCompleted);

    // Either stream can keep driving the session.
    REQUIRE(second->Write(ChatTurn(session_id, "and again?")));
    CHECK(WaitForTurnCompleted(*second));
    CHECK(WaitForTurnCompleted(*first));


    (void)DrainAndFinish(first);
    (void)DrainAndFinish(second);
}

TEST_CASE("a subscriber that stops reading cannot stall the session's turn",
          "[session_service][invariant]") {
    // THE INVARIANT (S5): the turn is never gated on any subscriber. A wedged
    // stream's queue drops its own oldest once full and latches a resync
    // notice; the live subscriber keeps receiving everything in order. The
    // old single-queue design ran the whole turn on the reader's backpressure:
    // one stalled client parked the worker.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"), {llm::StreamEvent{
                                                     llm::TextDeltaEvent{0, "chatty"}}});
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext wedged_context;
    auto wedged = fixture.stub->OpenSession(&wedged_context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();
    REQUIRE(wedged->Write(naming));

    // Attach #1 must COMPLETE before the live stream attaches. Subscribe()
    // decides resync-vs-direct-metadata by ever_subscribed_
    // (event_broadcaster.cpp), and gRPC orders two independent streams'
    // handlers neither way -- without this read the live stream could win
    // the race, attach first, and take the first-subscriber path (metadata
    // with no resync notice): a wrong-order test failure, not a server one
    // (observed ~1 run in 8). The wedged stream reads its attach metadata,
    // then goes silent -- everything after sits unread, which is the point.
    v1::ServerEvent event;
    REQUIRE(wedged->Read(&event));
    REQUIRE(event.has_session_metadata());

    grpc::ClientContext live_context;
    auto live = fixture.stub->OpenSession(&live_context);
    REQUIRE(live->Write(naming));

    // The live stream attached deterministically SECOND: it is told to
    // resync (it missed the wedged stream's window) before its own metadata.
    REQUIRE(live->Read(&event));
    REQUIRE(event.has_resync_required());
    REQUIRE(live->Read(&event));
    REQUIRE(event.has_session_metadata());

    REQUIRE(live->Write(ChatTurn(session_id, "hello")));
    // The live stream sees the whole turn -- the wedged one stopped reading
    // after its attach metadata, so this proves delivery does not wait on it.
    CHECK(WaitForTurnCompleted(*live));

    // The session survived the wedged reader.
    CHECK(fixture.sessions->Find(session_id) != nullptr);
    (void)DrainAndFinish(live);
    (void)DrainAndFinish(wedged);
}

TEST_CASE("CancelTurn over the wire ends the turn and leaves the session usable",
          "[session_service][invariant]") {
    // The reader thread's kCancel branch had never executed under test.
    // Cancellation was covered in-process only, so the one path that matters to a
    // real client -- a CancelTurn ClientEvent arriving mid-turn on the bidi
    // stream -- was assumed rather than exercised. The post-merge review then
    // changed exactly this path (Session::Cancel now bumps a generation instead
    // of latching a flag), which is the worst possible combination.
    //
    // A permission prompt is the rendezvous: it parks the worker at a known
    // point, so "mid-turn" is deterministic rather than a sleep.
    ServiceFixture fixture;
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran it"));
    // Turn 1 makes exactly ONE provider call: the cancel breaks the loop right
    // after the denied tool, before it would ask again. Scripting a second
    // response for it would silently hand that response to turn 2 instead.
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("second turn finished"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    // Turn 1: cancel instead of answering the prompt.
    v1::ServerEvent event;
    bool cancelled_turn_completed = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            v1::ClientEvent cancel;
            cancel.set_session_id(session_id);
            cancel.mutable_cancel();
            REQUIRE(stream->Write(cancel));
        }
        if (event.has_turn_completed()) {
            cancelled_turn_completed = true;
            break;
        }
    }
    // Emitted on every exit path, cancellation included -- a client that learns a
    // turn ended only by seeing it succeed hangs here.
    CHECK(cancelled_turn_completed);

    // Turn 2: the session is still alive AND still able to ask. A cancel that
    // poisoned the rendezvous would auto-deny here, silently, forever.
    REQUIRE(stream->Write(ChatTurn(session_id, "try again")));
    bool prompted_again = false;
    bool tool_ran = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            prompted_again = true;
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            REQUIRE(stream->Write(answer));
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) {
            tool_ran = !event.tool_execution().is_error();
        }
        if (event.has_turn_completed()) break;
    }
    (void)DrainAndFinish(stream);
    CHECK(prompted_again);
    CHECK(tool_ran);
}

TEST_CASE("a turn's ServerEvent payloads arrive in order", "[session_service]") {
    // The round-trip test checks that events arrive and carry the right
    // session_id; it never checked the ORDER, which is the part a client's state
    // machine actually depends on. TurnCompletedEvent arriving before the deltas
    // it summarises would break any client that treats it as the terminator --
    // which is the entire reason it exists.
    ServiceFixture fixture;
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "contents"));
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "a.txt"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "read it")));

    std::vector<std::string> order;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_stream_event()) {
            order.push_back(event.stream_event().has_message_stop() ? "message_stop" : "stream");
        } else if (event.has_tool_execution()) {
            order.push_back(event.tool_execution().started() ? "tool_start" : "tool_finish");
        } else if (event.has_turn_completed()) {
            order.push_back("turn_completed");
            break;
        }
    }
    (void)DrainAndFinish(stream);

    REQUIRE_FALSE(order.empty());
    // The terminator is last, and appears once. Everything else is what it
    // summarises, so anything after it would be unreachable to a conforming
    // client -- it stops reading here.
    CHECK(order.back() == "turn_completed");
    CHECK(std::count(order.begin(), order.end(), "turn_completed") == 1);

    // A tool is bracketed: started before finished, and both before the turn ends.
    const auto start = std::find(order.begin(), order.end(), "tool_start");
    const auto finish = std::find(order.begin(), order.end(), "tool_finish");
    REQUIRE(start != order.end());
    REQUIRE(finish != order.end());
    CHECK(start < finish);

    // The tool ran between two provider calls, so a message_stop precedes it and
    // another follows -- the shape of a turn with one tool round.
    const auto first_stop = std::find(order.begin(), order.end(), "message_stop");
    REQUIRE(first_stop != order.end());
    CHECK(first_stop < start);
    CHECK(std::count(order.begin(), order.end(), "message_stop") == 2);
}

TEST_CASE("a beside-turn command answers while a turn is in flight",
          "[session_service][commands][invariant]") {
    // THE DISPATCH SPLIT, and the only tier that can show it. A read-only
    // command runs on a short-lived task rather than on the reader thread --
    // running it inline would block the very stream its answer has to travel
    // back down, which is the deadlock the three-thread topology exists to
    // prevent, and queueing it would make it wait for the turn it is supposed to
    // run beside.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::BlockingBesideTurnCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    // Park the turn on a permission prompt, so "in flight" is a fact rather
    // than a race.
    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    // The turn is blocked. A beside-turn command must still be answered.
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-1");
    invocation.mutable_command()->set_name("peek");
    REQUIRE(stream->Write(invocation));

    bool answered = false;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-1") {
            CHECK(event.command_result().status() == v1::COMMAND_STATUS_OK);
            answered = true;
            break;
        }
    }
    CHECK(answered);

    // Release the turn so the fixture tears down cleanly.
    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_DENY);
    stream->Write(answer);
    (void)DrainAndFinish(stream);
}

namespace {

// A beside-turn command that answers only when released -- the flood test parks
// the whole command pool on it, which is the state in which saturation (and the
// refusal answer it owes each client) becomes observable.
class GatedReadOnlyCommand : public commands::HarnessCommand {
public:
    explicit GatedReadOnlyCommand(std::shared_ptr<std::atomic<bool>> release)
        : release_(std::move(release)) {}

    std::string_view Name() const override { return "gate"; }
    std::string_view Summary() const override { return "waits to be released"; }
    std::string_view Usage() const override { return "/gate"; }
    bool RunsBesideTurn() const override { return true; }

    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        while (!release_->load(std::memory_order_acquire)) std::this_thread::sleep_for(1ms);
        return commands::CommandResult::Ok("gated");
    }

private:
    std::shared_ptr<std::atomic<bool>> release_;
};

}  // namespace

TEST_CASE("a flood of beside-turn commands is bounded and every request is answered",
          "[session_service][commands]") {
    // The command pool replaced detached per-command threads, which made a
    // flood of beside-turn commands an unbounded pile of never-joined threads and
    // left a shutdown window where a still-running one held shared_ptrs into
    // registries being destroyed. Bounded means saturated posts are REFUSED --
    // and a refusal still owes each request_id an answer, never silence. If
    // this test hangs, a command task is being lost or leaked.
    ServiceFixture fixture;
    auto gate = std::make_shared<std::atomic<bool>>(false);
    fixture.commands.Register(std::make_unique<GatedReadOnlyCommand>(gate));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach();  // name the stream without submitting work
    REQUIRE(stream->Write(attach));

    constexpr int kCommands = 200;
    for (int i = 0; i < kCommands; ++i) {
        v1::ClientEvent invocation;
        invocation.set_session_id(session_id);
        auto* command = invocation.mutable_command();
        command->set_request_id("cmd-" + std::to_string(i));
        command->set_name("gate");
        REQUIRE(stream->Write(invocation));
    }

    // Collect answers on a reader thread: the pool's accepted-but-parked tasks
    // cannot answer until the gate opens, so a single-threaded Read() here
    // would block waiting for events that need the release below first.
    std::mutex mu;
    std::map<std::string, int> answers;  // request_id -> how many times answered
    auto reader = testing::RunInBackground([&] {
        v1::ServerEvent event;
        while (stream->Read(&event)) {
            if (event.has_command_result()) {
                std::lock_guard<std::mutex> lock(mu);
                ++answers[event.command_result().request_id()];
                if (static_cast<int>(answers.size()) >= kCommands) return true;
            }
        }
        return true;
    });

    std::this_thread::sleep_for(100ms);  // the pool has now saturated or parked
    gate->store(true, std::memory_order_release);
    REQUIRE(reader.WaitFor(10s));

    {
        std::lock_guard<std::mutex> lock(mu);
        REQUIRE(static_cast<int>(answers.size()) == kCommands);
        for (const auto& [request_id, count] : answers) {
            CHECK(count == 1);  // exactly one answer per request, ok or error
        }
    }
    (void)DrainAndFinish(stream);
}

TEST_CASE("a mutating command lands at a turn boundary, never mid-tool-cycle",
          "[session_service][commands][invariant]") {
    // Structural rather than checked: the worker pops one work item at a time
    // and RunTurn is atomic from its point of view, so a command can only land
    // between turns. What this asserts is that the queue is actually shared --
    // dispatching a mutating command straight to a task instead would let it
    // run between a tool_use and its tool_result, which is a hard 400.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "contents"));
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "a.txt"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);

    // Both sent before anything is read, so the command is queued while the turn
    // is still running.
    REQUIRE(stream->Write(ChatTurn(session_id, "read it")));
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-1");
    invocation.mutable_command()->set_name("record");
    REQUIRE(stream->Write(invocation));

    std::vector<std::string> order;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_tool_execution()) {
            order.push_back(event.tool_execution().started() ? "tool_start" : "tool_finish");
        } else if (event.has_turn_completed()) {
            order.push_back("turn_completed");
        } else if (event.has_command_result()) {
            order.push_back("command");
            break;
        }
    }
    (void)DrainAndFinish(stream);

    // The command ran AFTER the turn ended -- not between the tool's start and
    // its finish, which is where an immediate dispatch would have put it.
    REQUIRE(order.size() >= 2);
    CHECK(order.back() == "command");
    const auto finish = std::find(order.begin(), order.end(), "tool_finish");
    const auto completed = std::find(order.begin(), order.end(), "turn_completed");
    REQUIRE(finish != order.end());
    REQUIRE(completed != order.end());
    CHECK(finish < completed);
}

namespace {

// Claims beside-turn for every invocation while it also confirms -- the pair
// the registry can refuse only in its static form.
class ConfirmingBesideClaimCommand : public commands::HarnessCommand {
public:
    std::string_view Name() const override { return "askbeside"; }
    std::string_view Summary() const override { return "confirms, claims beside-turn"; }
    std::string_view Usage() const override { return "/askbeside"; }
    bool RequiresConfirmation() const override { return true; }
    bool RunsBesideTurnFor(const commands::CommandArgs&) const override { return true; }
    commands::CommandResult Execute(commands::CommandContext&,
                                     const commands::CommandArgs&) override {
        return commands::CommandResult::Ok("asked");
    }
};

}  // namespace

TEST_CASE("a confirming command waits for the turn boundary whatever RunsBesideTurnFor says",
          "[session_service][commands]") {
    // On the command pool its question would park a bounded slot on a human;
    // queued for the worker, it is asked only once the turn has ended.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<ConfirmingBesideClaimCommand>());
    REQUIRE(fixture.commands.Find("askbeside") != nullptr);
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("read", "contents"));
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "a.txt"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "read it")));
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-1");
    invocation.mutable_command()->set_name("askbeside");
    REQUIRE(stream->Write(invocation));

    std::vector<std::string> order;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_turn_completed()) {
            order.push_back("turn_completed");
        } else if (event.has_confirmation_request()) {
            order.push_back("confirm");
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            answer.mutable_confirmation_response()->set_request_id(
                event.confirmation_request().request_id());
            answer.mutable_confirmation_response()->set_chosen_option("No");
            REQUIRE(stream->Write(answer));
        } else if (event.has_command_result() && event.command_result().request_id() == "cmd-1") {
            order.push_back("command");
            break;
        }
    }
    (void)DrainAndFinish(stream);

    CHECK(order == std::vector<std::string>{"turn_completed", "confirm", "command"});
}

// --- Resume -------------------------------------------------------------------

namespace {

// Waits for a session to leave the registry, which happens when its stream
// closes and the termination completes.
void WaitForTerminated(agent::SessionRegistry& sessions, const std::string& session_id) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (sessions.Find(session_id) != nullptr && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    REQUIRE(sessions.Find(session_id) == nullptr);
}

grpc::Status ResumeOverWire(v1::SessionService::Stub& stub, const std::string& session_id,
                            v1::CreateSessionResponse* response, const std::string& model = {}) {
    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(session_id);
    request.set_model(model);
    return stub.CreateSession(&context, request, response);
}

}  // namespace

TEST_CASE("a stored session resumes with its history intact", "[session_service][resume]") {
    // The gap this closes: a transcript could be READ (GetMessages, ListSessions)
    // but not resumed -- the loop had no seeded-history path, so a reopened
    // session would either start blank or re-append the whole transcript as
    // duplicate rows.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("first answer"));
    fixture.Start();

    // Phase 1: an ordinary session, one turn, then the stream closes and it
    // terminates -- the transcript survives in SQLite.
    const std::string session_id = fixture.CreateSession();
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "remember the number 7")));
        REQUIRE(WaitForTurnCompleted(*stream));
        // S5.2: a bare drop only detaches now, so an explicit TERMINATE is
        // what actually ends the session -- this test wants it gone, for the
        // resume-from-store path below.
        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }
    WaitForTerminated(*fixture.sessions, session_id);

    // Phase 2: resume. The resumed incarnation gets its own script.
    fixture.script->steps.clear();
    fixture.Script(testing::TextResponse("it was 7"));

    v1::CreateSessionResponse resumed;
    REQUIRE(ResumeOverWire(*fixture.stub, session_id, &resumed).ok());
    CHECK(resumed.session().session_id() == session_id);  // the SAME session
    CHECK(resumed.session().message_count() == 2);        // its stored transcript

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "what number did I give you?")));
    REQUIRE(WaitForTurnCompleted(*stream));

    // The resumed session's provider received the stored history ahead of the
    // new turn -- asserted while the session is still alive (the Session holds
    // its provider). Removing the seeded-history load fails this: the provider
    // would see only the new user message. Requests are recorded in the SHARED
    // script: request 1 is phase 1's turn, request 2 is the resumed one.
    REQUIRE(fixture.script->requests.size() == 2);
    const auto& sent = fixture.script->requests.back().messages;
    REQUIRE(sent.size() == 3);
    CHECK(std::get<llm::TextBlock>(sent[0].content.front()).text == "remember the number 7");
    CHECK(std::get<llm::TextBlock>(sent[1].content.front()).text == "first answer");
    CHECK(std::get<llm::TextBlock>(sent[2].content.front()).text == "what number did I give you?");

    REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
    (void)DrainAndFinish(stream);
    WaitForTerminated(*fixture.sessions, session_id);

    // The transcript is one contiguous sequence: stored rows kept, new rows
    // continuing at MAX(seq) + 1, and NOTHING duplicated. Re-appending the
    // seed would show up here as repeated content.
    grpc::ClientContext messages_context;
    v1::GetMessagesRequest messages_request;
    messages_request.set_session_id(session_id);
    v1::GetMessagesResponse messages;
    REQUIRE(fixture.stub->GetMessages(&messages_context, messages_request, &messages).ok());
    REQUIRE(messages.messages_size() == 4);
    for (int i = 0; i < 4; ++i) {
        CHECK(messages.messages(i).seq() == 3 - i);  // descending on the wire
    }
    CHECK(messages.messages(3).message().content(0).text().text() == "remember the number 7");
    CHECK(messages.messages(2).message().content(0).text().text() == "first answer");
    CHECK(messages.messages(1).message().content(0).text().text() == "what number did I give you?");
    CHECK(messages.messages(0).message().content(0).text().text() == "it was 7");

    // Still exactly one session -- resume never mints a row.
    grpc::ClientContext list_context;
    v1::ListSessionsRequest list_request;
    list_request.set_include_all_dirs(true);
    v1::ListSessionsResponse list;
    REQUIRE(fixture.stub->ListSessions(&list_context, list_request, &list).ok());
    REQUIRE(list.sessions_size() == 1);
    CHECK(list.sessions(0).session_id() == session_id);
    CHECK(list.sessions(0).message_count() == 4);
}

TEST_CASE("resume validates its request", "[session_service][resume]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    SECTION("an unknown session is NOT_FOUND") {
        v1::CreateSessionResponse response;
        const auto status = ResumeOverWire(*fixture.stub, "01ARZ3NDEKTSV4RRFFQ69G5FAV", &response);
        CHECK(status.error_code() == grpc::StatusCode::NOT_FOUND);
    }

    SECTION("creation fields are refused rather than silently ignored") {
        const std::string session_id = fixture.CreateSession();
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_session_id(session_id);
        request.set_project_root((fixture.dir / "work").string());  // the stored root governs
        v1::CreateSessionResponse response;
        const auto status = fixture.stub->CreateSession(&context, request, &response);
        CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        // The refused resume left the original session untouched.
        CHECK(fixture.sessions->Find(session_id) != nullptr);
    }

    SECTION("a detached idle session is closed and revived") {
        // What a finished `minimal run` leaves: its stream only detached, so
        // the session is still open. The resume must not wait for the reaper.
        const std::string session_id = fixture.CreateSession();
        {
            grpc::ClientContext open_context;
            auto stream = fixture.stub->OpenSession(&open_context);
            REQUIRE(stream->Write(ChatTurn(session_id, "say hi")));
            REQUIRE(WaitForTurnCompleted(*stream));
            REQUIRE(DrainAndFinish(stream).ok());
        }
        const auto detached = fixture.sessions->Find(session_id);
        REQUIRE(detached != nullptr);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while ((detached->has_subscribers() || !detached->idle()) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        REQUIRE_FALSE(detached->has_subscribers());
        REQUIRE(detached->idle());

        v1::CreateSessionResponse response;
        REQUIRE(ResumeOverWire(*fixture.stub, session_id, &response).ok());
        CHECK(response.session().message_count() == 2);
        CHECK(detached->terminated());
        const auto revived = fixture.sessions->Find(session_id);
        REQUIRE(revived != nullptr);
        CHECK(revived != detached);
    }

    SECTION("an attached session is refused") {
        const std::string session_id = fixture.CreateSession();
        grpc::ClientContext open_context;
        auto stream = fixture.stub->OpenSession(&open_context);
        REQUIRE(stream->Write(ChatTurn(session_id, "stay open")));
        v1::ServerEvent event;
        REQUIRE(stream->Read(&event));  // attached now

        v1::CreateSessionResponse response;
        const auto status = ResumeOverWire(*fixture.stub, session_id, &response);
        CHECK(status.error_code() == grpc::StatusCode::ALREADY_EXISTS);

        (void)DrainAndFinish(stream);
    }

    SECTION("a child session resumes at its stored place, owned by nobody") {
        const auto parent = fixture.db->CreateSession("parent", "/p", "main");
        const auto child = fixture.db->CreateSession("child", "/p", "main", std::nullopt,
                                                     testing::ChildOf(parent.session_id));
        v1::CreateSessionResponse response;
        REQUIRE(ResumeOverWire(*fixture.stub, child.session_id, &response).ok());
        CHECK(response.session().launched_by_session_id() == parent.session_id);
        CHECK(response.session().root_session_id() == parent.session_id);
        CHECK(response.session().depth() == 1);
        const auto live = fixture.sessions->Find(child.session_id);
        REQUIRE(live != nullptr);
        CHECK(live->info().launched_by_session_id == parent.session_id);
        CHECK(live->info().root_session_id == parent.session_id);
        CHECK(live->info().depth == 1);
        // A person's resume: no task, so nobody owns it.
        CHECK_FALSE(live->owned());
    }
}

TEST_CASE("max_steps and plugin_options apply per stream: re-supplied on resume, never kept",
          "[session_service][resume][round_gate][max_steps]") {
    ServiceFixture fixture;
    auto gate = std::make_shared<OptionGate>();
    fixture.round_gates.SetAttribution("budget");
    fixture.round_gates.Register(gate);
    fixture.round_gates.ClearAttribution();
    for (int i = 0; i < 3; ++i) fixture.Script(testing::TextResponse("ok"));
    fixture.Start();

    // One turn on a fresh stream, then terminate; the TurnCompleted it ended with.
    const auto run = [&](const std::string& id) {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(id, "go")));
        v1::TurnCompletedEvent completed;
        v1::ServerEvent event;
        while (stream->Read(&event)) {
            if (event.has_turn_completed()) {
                completed = event.turn_completed();
                break;
            }
        }
        REQUIRE(stream->Write(EndSession(id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
        WaitForTerminated(*fixture.sessions, id);
        return completed;
    };
    const auto last_options = [&] {
        std::lock_guard lock(gate->mu);
        REQUIRE_FALSE(gate->seen.empty());
        return gate->seen.back();
    };

    grpc::ClientContext create_context;
    v1::CreateSessionRequest create;
    create.set_project_root((fixture.dir / "work").string());
    create.set_agent_preset("main");
    (*create.mutable_plugin_options())["budget"] = R"({"tag":"first"})";
    v1::CreateSessionResponse created;
    REQUIRE(fixture.stub->CreateSession(&create_context, create, &created).ok());
    const std::string id = created.session().session_id();
    CHECK_FALSE(run(id).hit_max_turns());
    CHECK(last_options() == nlohmann::json{{"tag", "first"}});

    // Resumed with its own: they apply.
    {
        grpc::ClientContext context;
        v1::CreateSessionRequest resume;
        resume.set_session_id(id);
        resume.set_max_steps(1);
        (*resume.mutable_plugin_options())["budget"] = R"({"tag":"second"})";
        v1::CreateSessionResponse response;
        REQUIRE(fixture.stub->CreateSession(&context, resume, &response).ok());
    }
    CHECK(run(id).hit_max_turns());
    CHECK(last_options() == nlohmann::json{{"tag", "second"}});

    // Resumed with none: nothing carried over from the last stream.
    v1::CreateSessionResponse bare;
    REQUIRE(ResumeOverWire(*fixture.stub, id, &bare).ok());
    CHECK_FALSE(run(id).hit_max_turns());
    CHECK(last_options().is_null());
}

TEST_CASE("a session whose stored preset was deleted resumes on a preset the resume names",
          "[session_service][resume]") {
    // Without this a deleted preset stranded its sessions: every resume
    // re-resolved the stored name and failed, and nothing could name another.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    const auto row = fixture.db->CreateSession("orphaned", (fixture.dir / "work").string(), "deleted");

    v1::CreateSessionResponse response;
    {
        const auto status = ResumeOverWire(*fixture.stub, row.session_id, &response);
        CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
        CHECK(fixture.db->GetSession(row.session_id)->agent_preset == "deleted");  // untouched
    }

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(row.session_id);
    request.set_agent_preset("main");
    REQUIRE(fixture.stub->CreateSession(&context, request, &response).ok());
    CHECK(response.session().session_id() == row.session_id);
    CHECK(response.session().agent_preset() == "main");

    // Durable: the next plain resume reopens on the named preset.
    fixture.sessions->Terminate(row.session_id);
    WaitForTerminated(*fixture.sessions, row.session_id);
    v1::CreateSessionResponse again;
    REQUIRE(ResumeOverWire(*fixture.stub, row.session_id, &again).ok());
    CHECK(again.session().agent_preset() == "main");
}

TEST_CASE("resume repairs a transcript torn mid-tool-sequence", "[session_service][resume]") {
    // The torn state is what a CRASH leaves: the assistant's tool_use persisted,
    // its results never written. A live cancellation cannot produce it -- a
    // cancelled turn still appends denial results before breaking -- so the rows
    // are crafted directly, exactly as a killed server process would leave them.
    // Replaying the tail as-is is a hard 400 on both wire formats, so resume
    // must persist synthesized error results BEFORE the session runs.
    ServiceFixture fixture;
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran it"));
    fixture.Script(testing::TextResponse("recovered"));
    fixture.Start();

    const auto row = fixture.db->CreateSession("", (fixture.dir / "work").string(), "main");
    fixture.db->AppendMessage(row.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"build it"}}});
    llm::Message tool_use{llm::Role::Assistant, {}};
    tool_use.content.push_back(llm::ToolUseBlock{"call-1", "bash", {{"command", "make"}}});
    fixture.db->AppendMessage(row.session_id, tool_use);
    // ...and nothing after it: the process died before results were appended.

    v1::CreateSessionResponse resumed;
    REQUIRE(ResumeOverWire(*fixture.stub, row.session_id, &resumed).ok());

    // The repair is a REAL persisted row: user-role, one error ToolResultBlock
    // per unanswered tool_use, sitting between the torn tail and anything the
    // resumed session appends.
    grpc::ClientContext messages_context;
    v1::GetMessagesRequest messages_request;
    messages_request.set_session_id(row.session_id);
    v1::GetMessagesResponse messages;
    REQUIRE(fixture.stub->GetMessages(&messages_context, messages_request, &messages).ok());
    REQUIRE(messages.messages_size() == 3);
    CHECK(messages.messages(2).seq() == 0);  // user "build it"
    CHECK(messages.messages(1).seq() == 1);  // assistant tool_use
    REQUIRE(messages.messages(0).seq() == 2);
    REQUIRE(messages.messages(0).message().role() == v1::ROLE_USER);
    REQUIRE(messages.messages(0).message().content_size() == 1);
    REQUIRE(messages.messages(0).message().content(0).has_tool_result());
    CHECK(messages.messages(0).message().content(0).tool_result().tool_use_id() == "call-1");
    CHECK(messages.messages(0).message().content(0).tool_result().is_error());

    // And the resumed session actually runs on top of the repair.
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(row.session_id, "carry on")));
    REQUIRE(WaitForTurnCompleted(*stream));

    // Its first provider call saw the repaired history -- a dangling tool_use
    // reaching the provider would mean the repair never happened.
    REQUIRE(fixture.script->requests.size() == 1);
    const auto& sent = fixture.script->requests.front().messages;
    REQUIRE(sent.size() == 4);
    REQUIRE(sent[2].content.size() == 1);
    const auto* repair = std::get_if<llm::ToolResultBlock>(&sent[2].content.front());
    REQUIRE(repair != nullptr);
    CHECK(repair->tool_use_id == "call-1");
    CHECK(repair->is_error);

    REQUIRE(stream->Write(EndSession(row.session_id, v1::EndSession::TERMINATE)));
    (void)DrainAndFinish(stream);
    WaitForTerminated(*fixture.sessions, row.session_id);
}

TEST_CASE("a failed resume leaves the stored session intact", "[session_service][resume]") {
    // Unlike fresh creation -- which rolls back its just-minted row when the
    // Session fails to construct -- a failed resume must never touch the row:
    // it is the user's existing session, not one this call made.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Script(testing::TextResponse("and again"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();

    // A resume that fails validation never reaches the registry.
    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(session_id);
    request.set_name("something else");
    v1::CreateSessionResponse response;
    CHECK(fixture.stub->CreateSession(&context, request, &response).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);

    grpc::ClientContext list_context;
    v1::ListSessionsRequest list_request;
    list_request.set_include_all_dirs(true);
    v1::ListSessionsResponse list;
    REQUIRE(fixture.stub->ListSessions(&list_context, list_request, &list).ok());
    REQUIRE(list.sessions_size() == 1);
    CHECK(list.sessions(0).session_id() == session_id);
}

TEST_CASE("a store fault on resume is never reported as a missing session",
          "[session_service][resume][robustness]") {
    // GetSession used to answer nullopt for SQLITE_BUSY/IOERR/CORRUPT exactly
    // as for an absent row, so a transient store fault told the client "no such
    // session" -- the one answer it cannot recover from -- and the handler's
    // unchecked re-read dereference was UB. The store now throws on failure and
    // the handler maps it to INTERNAL. Corruption meeting the query or not is
    // nondeterministic (same harness as the store-level tests); the invariant
    // is one-directional and deterministic: a session that EXISTS is never
    // answered NOT_FOUND, and the handler never crashes.
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("first answer"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hello")));
        REQUIRE(WaitForTurnCompleted(*stream));
        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }
    WaitForTerminated(*fixture.sessions, session_id);

    // Scribble the database files the service's connection has open. In WAL
    // mode the freshly-committed rows live in the -wal file until a checkpoint,
    // so both are scribbled: whichever read meets the damage fails loudly
    // (SQLITE_CORRUPT/IOERR) and must surface as INTERNAL -- never as
    // NOT_FOUND for a session that exists.
    for (const auto* suffix : {"", "-wal"}) {
        std::error_code ec;
        const auto db_path =
            std::filesystem::path(fixture.dir / "sessions.db").string() + suffix;
        const auto size = std::filesystem::file_size(db_path, ec);
        if (ec || size < 2048) continue;
        std::fstream file(db_path, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(file);
        file.seekp(static_cast<std::streamoff>(size) / 2);
        const std::string garbage(static_cast<std::size_t>(size) / 4, '\xa5');
        file.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }

    v1::CreateSessionResponse resumed;
    const auto status = ResumeOverWire(*fixture.stub, session_id, &resumed);
    CHECK(status.error_code() != grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("the model flag applies on resume, and a malformed one is refused there too",
          "[session_service][resume][invariant]") {
    // CROSS-FEATURE: resume builds its own SessionParams, so it silently dropped
    // the model override -- the client sent it, the server accepted the request,
    // and nothing happened. That is precisely the failure resume's own field
    // checks refuse to make for name/agent_preset/project_root.
    //
    // It APPLIES rather than being rejected because a model the user names is a
    // property of the invocation, like run_mode, and the override is in-memory
    // only -- a resumed session has none of its own to preserve.
    ServiceFixture fixture;
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"main",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost/v1"},
                                     {"models",
                                      {{"test-model", nlohmann::json::object()},
                                       {"other-model", {{"max_tokens", 512}}}}}}}}}}
                      .dump());
    fixture.Script(testing::TextResponse("first"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hello")));
        REQUIRE(WaitForTurnCompleted(*stream));
        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }
    WaitForTerminated(*fixture.sessions, session_id);

    SECTION("a well-formed override takes effect on the resumed session") {
        fixture.script->steps.clear();
        fixture.Script(testing::TextResponse("resumed"));

        v1::CreateSessionResponse resumed;
        REQUIRE(ResumeOverWire(*fixture.stub, session_id, &resumed, "main/other-model").ok());

        auto session = fixture.sessions->Find(session_id);
        REQUIRE(session != nullptr);
        CHECK(session->preset().model_ref.str() == "main/other-model");
        REQUIRE(session->preset().max_tokens.has_value());
        CHECK(*session->preset().max_tokens == 512);
    }

    SECTION("a malformed override is INVALID_ARGUMENT, not a silent no-op") {
        v1::CreateSessionResponse resumed;
        const auto status = ResumeOverWire(*fixture.stub, session_id, &resumed, "no-slash");
        CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        CHECK(fixture.sessions->Find(session_id) == nullptr);  // not opened
    }
}

TEST_CASE("a resumed session restores the model persisted with it",
          "[session_service][resume][invariant]") {
    // THE RESTART BUG: the model override used to live only in server memory,
    // so create-with---model, close, restart, resume re-resolved the bare
    // preset and its default model won -- the user's choice silently undone.
    // The choice now rides the session row, and a model-LESS resume restores
    // it. (The TUI's picker resume sends no model; this is its exact shape.)
    ServiceFixture fixture;
    fixture.Write("providers.json",
                  nlohmann::json{{"providers",
                                  {{"main",
                                    {{"backend", "fake"},
                                     {"url", "http://localhost/v1"},
                                     {"models",
                                      {{"test-model", nlohmann::json::object()},
                                       {"other-model", {{"max_tokens", 512}}}}}}}}}}
                      .dump());
    fixture.Script(testing::TextResponse("first"));
    fixture.Start();

    // Created WITH --model, one turn, then terminated -- the transcript and
    // the model choice both survive in SQLite.
    grpc::ClientContext create_context;
    v1::CreateSessionRequest create_request;
    create_request.set_project_root((fixture.dir / "work").string());
    create_request.set_agent_preset("main");
    create_request.set_model("main/other-model");
    v1::CreateSessionResponse created;
    REQUIRE(fixture.stub->CreateSession(&create_context, create_request, &created).ok());
    const std::string session_id = created.session().session_id();
    // The row already carries the choice at creation time.
    REQUIRE(fixture.db->GetSession(session_id).has_value());
    CHECK(*fixture.db->GetSession(session_id)->model == "main/other-model");
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(session_id, "hello")));
        REQUIRE(WaitForTurnCompleted(*stream));
        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }
    WaitForTerminated(*fixture.sessions, session_id);

    SECTION("a model-less resume restores the stored choice") {
        v1::CreateSessionResponse resumed;
        REQUIRE(ResumeOverWire(*fixture.stub, session_id, &resumed).ok());

        auto session = fixture.sessions->Find(session_id);
        REQUIRE(session != nullptr);
        CHECK(session->preset().model_ref.str() == "main/other-model");
        REQUIRE(session->preset().max_tokens.has_value());
        CHECK(*session->preset().max_tokens == 512);
    }

    SECTION("a resume with its own model rewrites the stored choice") {
        // "Continue this conversation, but on the other model": the request
        // outranks the row, and the row is brought up to date -- the NEXT
        // model-less resume keeps THIS choice, not the superseded one.
        v1::CreateSessionResponse resumed;
        REQUIRE(ResumeOverWire(*fixture.stub, session_id, &resumed, "main/test-model").ok());

        auto session = fixture.sessions->Find(session_id);
        REQUIRE(session != nullptr);
        CHECK(session->preset().model_ref.str() == "main/test-model");
        CHECK(*fixture.db->GetSession(session_id)->model == "main/test-model");
    }
}

TEST_CASE("a resumed session reopens on the preset /agent last switched it to",
          "[session_service][resume][invariant]") {
    // /agent used to change only the live session: a resume re-read the row's
    // CREATION preset, silently reverting the switch -- and stranding the
    // session if that original preset was later deleted.
    ServiceFixture fixture;
    fixture.Write("agents/other.md",
                  "---\nname: other\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n  tools-fs: {enabled_tools: [read]}\n"
                  "  test: {enabled_tools: [manual_tool, auto_tool]}\n---\nYou also help.\n");
    for (auto& command : commands_core::MakeCoreCommands()) {
        fixture.commands.Register(std::move(command));
    }
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    {
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        const auto set = RunCommand(stream, session_id, "agent", {"other"});
        REQUIRE(set.has_value());
        CHECK(set->status() == v1::COMMAND_STATUS_OK);
        CHECK(fixture.db->GetSession(session_id)->agent_preset == "other");

        REQUIRE(stream->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
        (void)DrainAndFinish(stream);
    }
    WaitForTerminated(*fixture.sessions, session_id);

    // The original preset is gone; the session still opens, on its last one.
    std::filesystem::remove(fixture.dir / "agents" / "main.md");
    v1::CreateSessionResponse resumed;
    REQUIRE(ResumeOverWire(*fixture.stub, session_id, &resumed).ok());
    CHECK(resumed.session().agent_preset() == "other");
}

TEST_CASE("a client-supplied page limit is clamped, not trusted",
          "[session_service][scrollback]") {
    // `limit` is a wire int32 with a floor and, until this, no ceiling.
    // SessionDatabase binds `limit + 1` for the has-more probe, so INT32_MAX is
    // signed overflow -- and in practice binds a NEGATIVE limit, which SQLite
    // reads as no limit at all. One request then loads the whole transcript:
    // every row decoded, every message copied into one proto response. That is
    // the O(n) blowup the keyset paging exists to prevent, and it is reachable
    // from any client that can reach the socket.
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    // More rows than the ceiling, or the assertion below passes on a short
    // transcript whether or not anything clamps.
    for (int i = 0; i < 1010; ++i) {
        fixture.db->AppendMessage(
            session_id, llm::Message{llm::Role::User, {llm::TextBlock{"m" + std::to_string(i)}}}, 0);
    }

    grpc::ClientContext context;
    v1::GetMessagesRequest request;
    request.set_session_id(session_id);
    request.set_limit(std::numeric_limits<std::int32_t>::max());
    v1::GetMessagesResponse response;

    // Answered normally rather than refused: asking for more than we serve is
    // not an error, and has_more already tells the client to page.
    REQUIRE(fixture.stub->GetMessages(&context, request, &response).ok());
    CHECK(response.messages_size() == 1000);
    CHECK(response.has_more());

    grpc::ClientContext list_context;
    v1::ListSessionsRequest list;
    list.set_include_all_dirs(true);
    list.set_limit(std::numeric_limits<std::int32_t>::max());
    v1::ListSessionsResponse listed;
    REQUIRE(fixture.stub->ListSessions(&list_context, list, &listed).ok());
    CHECK(listed.sessions_size() <= 1000);  // one session here; the clamp is the same call
}

TEST_CASE("an LLM command mid-turn pauses the turn, runs at the boundary, then resumes",
          "[session_service][commands][invariant]") {
    // /compact typed during a long turn used to be refused ("cancel it
    // first"), and before that silently queued to run minutes later against a
    // context that had moved on. Now the reader pauses the turn: it stops at
    // its next tool-call return, the command runs there, and the pause the
    // command raised is lifted so the model continues from the tool result.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingLlmCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    // Park the turn on a permission prompt, so "in flight" is a fact rather
    // than a race.
    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-llm");
    invocation.mutable_command()->set_name("llmrecord");
    REQUIRE(stream->Write(invocation));

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    // The order is the contract: the first turn ends PAUSED, the command
    // answers, and the continuation turn then completes on its own.
    std::vector<std::string> order;
    std::optional<v1::CommandResult> llm_result;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-llm") {
            llm_result = event.command_result();
            order.push_back("command");
        }
        if (event.has_turn_completed()) {
            order.push_back(event.turn_completed().stop_reason() == v1::STOP_REASON_PAUSED
                                ? "paused"
                                : "completed");
            if (order.back() == "completed") break;
        }
    }
    (void)DrainAndFinish(stream);

    REQUIRE(llm_result.has_value());
    CHECK(llm_result->status() == v1::COMMAND_STATUS_OK);
    CHECK(order == std::vector<std::string>{"paused", "command", "completed"});
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    CHECK_FALSE(session->paused());
}

TEST_CASE("a fencing command mid-turn pauses the turn, runs at the boundary, then resumes",
          "[session_service][commands][hot_reload]") {
    // /reload's route: not an LLMCommand, yet typed mid-turn it lands at the
    // next tool-call return rather than after the turn -- and, unlike
    // /compact, a second one is not refused.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingFencedCommand>());
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    for (const char* id : {"fence-1", "fence-2"}) {
        v1::ClientEvent invocation;
        invocation.set_session_id(session_id);
        invocation.mutable_command()->set_request_id(id);
        invocation.mutable_command()->set_name("fencerecord");
        REQUIRE(stream->Write(invocation));
    }
    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    std::vector<std::string> order;
    int ok = 0;
    while (stream->Read(&event)) {
        if (event.has_command_result()) {
            if (event.command_result().status() == v1::COMMAND_STATUS_OK) ++ok;
            order.push_back("command");
        }
        if (event.has_turn_completed()) {
            order.push_back(event.turn_completed().stop_reason() == v1::STOP_REASON_PAUSED
                                ? "paused"
                                : "completed");
            if (order.back() == "completed") break;
        }
    }
    (void)DrainAndFinish(stream);

    CHECK(ok == 2);
    CHECK(order == std::vector<std::string>{"paused", "command", "command", "completed"});
    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    CHECK_FALSE(session->paused());
}

TEST_CASE("a fencing command fences even before the project's commands are cached",
          "[session_service][commands][hot_reload][regression]") {
    // With no project catalog cached yet the reader queued every command
    // plainly for the worker: /compact and /reload waited out the turn.
    struct NoCommands : commands::ProjectCommandProvider {
        void RegisterProjectCommands(commands::CommandRegistry&,
                                     const std::filesystem::path&) const override {}
        std::string ProjectCommandsFingerprint(const std::filesystem::path&) const override {
            return "fp";
        }
    };
    NoCommands provider;
    const commands::ProjectCommandSource source(provider);
    ServiceFixture fixture;
    fixture.project_commands = &source;
    fixture.commands.Register(std::make_unique<testing::RecordingFencedCommand>());
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));
    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());
    REQUIRE(source.Cached(fixture.dir / "work") == nullptr);

    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("fence");
    invocation.mutable_command()->set_name("fencerecord");
    REQUIRE(stream->Write(invocation));
    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    std::vector<std::string> order;
    while (stream->Read(&event)) {
        if (event.has_command_result()) order.push_back("command");
        if (event.has_turn_completed()) {
            order.push_back(event.turn_completed().stop_reason() == v1::STOP_REASON_PAUSED
                                ? "paused"
                                : "completed");
            if (order.back() == "completed") break;
        }
    }
    (void)DrainAndFinish(stream);
    CHECK(order == std::vector<std::string>{"paused", "command", "completed"});
}

TEST_CASE("a second LLM command is refused while the first is still pending",
          "[session_service][commands][invariant]") {
    // Compaction is exclusive: two /compact typed during one turn would
    // summarize the fresh summary a second time.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingLlmCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    for (const char* id : {"cmd-1", "cmd-2"}) {
        v1::ClientEvent invocation;
        invocation.set_session_id(session_id);
        invocation.mutable_command()->set_request_id(id);
        invocation.mutable_command()->set_name("llmrecord");
        REQUIRE(stream->Write(invocation));
    }

    // The refusal is answered from the reader, while the turn is still
    // parked on the prompt -- the first command cannot have run yet.
    std::optional<v1::CommandResult> second;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-2") {
            second = event.command_result();
            break;
        }
    }
    REQUIRE(second.has_value());
    CHECK(second->status() == v1::COMMAND_STATUS_ERROR);
    CHECK(second->message().find("already scheduled") != std::string::npos);

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    std::optional<v1::CommandResult> first;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-1") {
            first = event.command_result();
        }
        if (event.has_turn_completed() &&
            event.turn_completed().stop_reason() != v1::STOP_REASON_PAUSED) {
            break;
        }
    }
    REQUIRE(first.has_value());
    CHECK(first->status() == v1::COMMAND_STATUS_OK);

    // The latch is released once the first has run: a later one is accepted.
    v1::ClientEvent again;
    again.set_session_id(session_id);
    again.mutable_command()->set_request_id("cmd-3");
    again.mutable_command()->set_name("llmrecord");
    REQUIRE(stream->Write(again));
    std::optional<v1::CommandResult> third;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-3") {
            third = event.command_result();
            break;
        }
    }
    (void)DrainAndFinish(stream);
    REQUIRE(third.has_value());
    CHECK(third->status() == v1::COMMAND_STATUS_OK);
}

TEST_CASE("an LLM command mid-turn leaves a pause the user already held",
          "[session_service][commands]") {
    // Only a pause the command itself raised is lifted: an operator who had
    // paused to reconfigure must not find the turn resumed under them.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingLlmCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    session->SetPaused(true);

    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-llm");
    invocation.mutable_command()->set_name("llmrecord");
    REQUIRE(stream->Write(invocation));

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    std::optional<v1::CommandResult> llm_result;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-llm") {
            llm_result = event.command_result();
            break;
        }
    }
    REQUIRE(llm_result.has_value());
    CHECK(llm_result->status() == v1::COMMAND_STATUS_OK);
    CHECK(session->paused());

    session->SetPaused(false);  // let the continuation finish for teardown
    (void)DrainAndFinish(stream);
}

TEST_CASE("an LLM command mid-turn leaves a pause the user re-asserted while it waited",
          "[session_service][commands]") {
    // The command raised the pause, but the operator then paused too (a no-op
    // on the flag, and the user's say all the same): lifting it at the
    // boundary would resume the turn against the operator's latest choice.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingLlmCommand>());
    fixture.tools.Register(
        std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "build it")));

    v1::ServerEvent event;
    std::string permission_id;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            permission_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(permission_id.empty());

    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-llm");
    invocation.mutable_command()->set_name("llmrecord");
    REQUIRE(stream->Write(invocation));

    // The command's own pause landing proves it was accepted; only then is
    // the user's pause a re-assertion rather than a pause the command found.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!session->paused() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(session->paused());
    session->SetPaused(true);

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(permission_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    std::optional<v1::CommandResult> llm_result;
    while (stream->Read(&event)) {
        if (event.has_command_result() && event.command_result().request_id() == "cmd-llm") {
            llm_result = event.command_result();
            break;
        }
    }
    REQUIRE(llm_result.has_value());
    CHECK(llm_result->status() == v1::COMMAND_STATUS_OK);
    CHECK(session->paused());

    session->SetPaused(false);  // let the continuation finish for teardown
    (void)DrainAndFinish(stream);
}

TEST_CASE("an attach to a paused session says paused, and the resync says no turn runs",
          "[session_service]") {
    // Every other metadata emission carried the pause state; the attach-time
    // one did not, so every attach to a paused session read "running".
    ServiceFixture fixture;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext first_context;
    auto first = fixture.stub->OpenSession(&first_context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();
    v1::ServerEvent event;
    REQUIRE(first->Write(naming));
    REQUIRE(first->Read(&event));
    REQUIRE(event.has_session_metadata());
    CHECK_FALSE(event.session_metadata().paused());

    auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    session->SetPaused(true);

    grpc::ClientContext second_context;
    auto second = fixture.stub->OpenSession(&second_context);
    REQUIRE(second->Write(naming));
    REQUIRE(second->Read(&event));
    REQUIRE(event.has_resync_required());
    REQUIRE(event.resync_required().has_turn_in_flight());
    CHECK_FALSE(event.resync_required().turn_in_flight());
    // The first stream's pause notice may ride ahead of the attach metadata
    // on this one; the attach-time event is the one addressed to it.
    bool saw_paused_metadata = false;
    while (second->Read(&event)) {
        if (event.has_session_metadata()) {
            saw_paused_metadata = event.session_metadata().paused();
            break;
        }
    }
    CHECK(saw_paused_metadata);

    session->SetPaused(false);
    (void)DrainAndFinish(first);
    (void)DrainAndFinish(second);
}

TEST_CASE("an unknown command is answered immediately, not after the turn",
          "[session_service][commands]") {
    // It used to be queued behind the running turn purely to be told "unknown
    // command" minutes later. Nothing about that reply depends on the worker.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<testing::RecordingCommand>());
    // The turn PARKS in its tool until the answer is in: with an instant tool
    // the whole turn could finish before the server even read the command off
    // the stream (a loaded runner), and "overtakes" would be unfalsifiable.
    std::atomic<bool> tool_started{false};
    auto gated = std::make_unique<testing::GatedTool>("read", tool_started);
    testing::GatedTool* gate = gated.get();
    fixture.tools.Register(std::move(gated));
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "a.txt"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "read it")));
    v1::ClientEvent invocation;
    invocation.set_session_id(session_id);
    invocation.mutable_command()->set_request_id("cmd-x");
    invocation.mutable_command()->set_name("no-such-command");
    REQUIRE(stream->Write(invocation));

    // Arrives BEFORE turn_completed: the answer overtakes the turn it was not
    // waiting on.
    bool saw_turn_completed = false;
    std::optional<v1::CommandResult> result;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_turn_completed()) saw_turn_completed = true;
        if (event.has_command_result()) {
            result = event.command_result();
            break;
        }
    }
    gate->Release();   // the turn may not have reached the tool yet; then it never parks
    (void)DrainAndFinish(stream);

    REQUIRE(result.has_value());
    CHECK(result->status() == v1::COMMAND_STATUS_ERROR);
    CHECK(result->message().find("unknown command") != std::string::npos);
    CHECK_FALSE(saw_turn_completed);
}

TEST_CASE("observers see every tool call and the turn's tool list",
          "[session_service][observer][invariant]") {
    // BOTH HALVES OF THE CONTRACT WERE DECLARED AND NEITHER WAS PRODUCED.
    // ARCHITECTURE.md documents OnToolExecuted as one of the four SessionObserver
    // hooks and TurnSummary::tool_names_invoked as part of the payload; track I
    // is checked off. But NotifyToolExecuted's only caller in the entire tree was
    // its own unit test, and RunOneTurn built TurnSummary without ever setting
    // tool_names_invoked. A plugin author implementing the documented interface
    // got silence and an empty vector -- worse than the hook not existing,
    // because it reads as working.
    struct Recorder : agent::SessionObserver {
        std::mutex mu;
        std::vector<std::string> executed;
        std::vector<std::string> summarized;
        std::string permission_key;
        std::string plugin;
        void OnToolExecuted(const agent::SessionInfo&,
                            const agent::ToolInvocation& invocation) override {
            std::lock_guard<std::mutex> lock(mu);
            executed.push_back(invocation.tool_name);
            permission_key = invocation.permission_key;
            plugin = invocation.plugin;
        }
        void OnTurnCompleted(const agent::SessionInfo&,
                             const agent::TurnSummary& summary) override {
            std::lock_guard<std::mutex> lock(mu);
            summarized = summary.tool_names_invoked;
        }
    };

    ServiceFixture fixture;
    auto recorder = std::make_shared<Recorder>();
    // Registered as tools-fs would register it, so the owning-plugin label
    // has something to report.
    fixture.tools.SetAttribution("tools-fs");
    fixture.tools.Register(std::make_unique<testing::FakeTool>("read", "contents"));
    fixture.tools.ClearAttribution();
    fixture.Script(testing::ToolUseResponse("call-1", "read", {{"path", "a.txt"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();
    // After Start(): the fixture builds the observer registry there, and every
    // session is created later still, so nothing is missed.
    fixture.observers->Register(recorder);

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "read it")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);
    // The worker sends the wire's TurnCompleted, THEN queues OnTurnCompleted
    // on the observer dispatcher, then goes idle. Seeing TurnCompleted is no
    // proof the notification is queued; the worker going idle is. (Idle,
    // not terminated: a terminated session also ends the wait.)
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    REQUIRE(session->WaitForIdleForTesting(5s));
    REQUIRE_FALSE(session->terminated());
    fixture.observers->WaitForIdleForTesting();

    std::lock_guard<std::mutex> lock(recorder->mu);
    CHECK((recorder->executed == std::vector<std::string>{"read"}));
    CHECK((recorder->summarized == std::vector<std::string>{"read"}));
    // The labels core.post_tool_use filters on (hook_observer_bridge): they
    // were registered as filterable but never produced.
    CHECK(recorder->permission_key == "read");
    CHECK(recorder->plugin == "tools-fs");
}

TEST_CASE("an advisor answers Ask; abstention still reaches the human over the wire",
          "[session_service][advisor]") {
    // The full advisor path over a real socket, through the real plugin loader:
    // auto_tool is allowed by the fixture advisor without a prompt; manual_tool
    // is abstained on, so the wire prompt arrives and a human answer -- the
    // AllowOnly-forbidden path -- completes the turn.
    ServiceFixture fixture;
    fixture.service_permissions.advisor = "fixture-advisor";
    fixture.tools.Register(std::make_unique<testing::FakeTool>("auto_tool", "auto ran"));
    fixture.tools.Register(std::make_unique<testing::FakeTool>("manual_tool", "manual ran"));
    fixture.LoadAdvisorPlugin();
    fixture.Script(testing::ToolUseResponse("call-1", "auto_tool", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("auto done"));
    fixture.Script(testing::ToolUseResponse("call-2", "manual_tool", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("manual done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "run auto")));

    v1::ServerEvent event;
    bool prompted = false;
    bool answered = false;
    int tool_finishes = 0;
    int turn_completions = 0;
    bool second_turn_sent = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            prompted = true;
            // The advisor allowed auto_tool without a prompt; the ONLY prompt on
            // this stream is the abstained manual_tool.
            CHECK(event.permission_request().tool_name() == "manual_tool");
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            REQUIRE(stream->Write(answer));
            answered = true;
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) ++tool_finishes;
        if (event.has_turn_completed()) {
            ++turn_completions;
            if (turn_completions == 1) {
                // The stream stays open across the terminator; turn 2 exercises
                // the abstention path.
                REQUIRE(stream->Write(ChatTurn(session_id, "run manual")));
                second_turn_sent = true;
            }
        }
        if (event.has_error()) break;
        if (turn_completions == 2) break;
    }
    (void)DrainAndFinish(stream);

    CHECK(answered);
    CHECK(prompted);
    CHECK(second_turn_sent);
    CHECK(tool_finishes == 2);        // both tools ran
    CHECK(turn_completions == 2);     // and the turn terminator closed each turn
}

// --- Session traversal (rewind) over the real channel ------------------------

// The decision-advisor E2E: the SHIPPED advisor -- its own sources behind a
// fixture .so, registered through the real loader with a config slice, named
// by settings.json's permissions.advisor -- resolves an Ask over a real socket, against a loopback
// stub standing in for the System One endpoint. This is the full length of the
// track-J path with the production plugin at the end of it: the same registration
// attribution permissions.advisor selects on, the same composition in
// FinishSessionWiring, the same thresholds, and the same grant behavior.
TEST_CASE("the decision-advisor answers a clear Ask and abstains on an unsettled hazard",
          "[session_service][advisor][typesafe]") {
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("auto_tool", "auto ran"));
    fixture.tools.Register(std::make_unique<testing::FakeTool>("manual_tool", "manual ran"));

    // Two responses consumed in arrival order across the two tool calls, each
    // answering every hazard alike: call 1 (auto_tool) -> all a clear no,
    // allowed; call 2 (manual_tool) -> all unsettled, the abstain path.
    JevStubServer stub({JevFixtureBody("stub-clear-response.json"),
                        JevFixtureBody("stub-unsettled-response.json")});

    // Load the REAL advisor through the REAL loader, with the stub URL riding
    // the config slice -- a plugins.d file in miniature.
    fixture.LoadAdvisorPlugin(nlohmann::json{{"endpoint", stub.url()}},
                              "decision-advisor-fixture.so");
    fixture.service_permissions.advisor = "decision-advisor-fixture";
    fixture.Script(testing::ToolUseResponse("call-1", "auto_tool", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("auto done"));
    fixture.Script(testing::ToolUseResponse("call-2", "manual_tool", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("manual done"));
    fixture.Start();

    const std::string session_id = fixture.CreateSession();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "run auto")));

    v1::ServerEvent event;
    bool prompted = false;
    bool answered = false;
    int tool_finishes = 0;
    int turn_completions = 0;
    bool second_turn_sent = false;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            prompted = true;
            // The advisor auto-allowed auto_tool (the stub's first response);
            // the ONLY prompt on this stream is manual_tool -- its unsettled
            // answers abstained and fell through to the wire checker, the
            // human, exactly as designed.
            CHECK(event.permission_request().tool_name() == "manual_tool");
            v1::ClientEvent answer;
            answer.set_session_id(session_id);
            auto* response = answer.mutable_permission_response();
            response->set_request_id(event.permission_request().request_id());
            response->set_decision(v1::PERMISSION_DECISION_ALLOW);
            REQUIRE(stream->Write(answer));
            answered = true;
        }
        if (event.has_tool_execution() && !event.tool_execution().started()) ++tool_finishes;
        if (event.has_turn_completed()) {
            ++turn_completions;
            if (turn_completions == 1) {
                REQUIRE(stream->Write(ChatTurn(session_id, "run manual")));
                second_turn_sent = true;
            }
        }
        if (event.has_error()) break;
        if (turn_completions == 2) break;
    }
    (void)DrainAndFinish(stream);

    CHECK(answered);
    CHECK(prompted);
    CHECK(second_turn_sent);
    CHECK(tool_finishes == 2);
    CHECK(turn_completions == 2);
}

// --- Session traversal (rewind) over the real channel (original) --------------

// Drives a full interactive session on ONE stream -- closing a stream
// terminates the session, so turn 1, the rewind, and the fork turn all share
// it, exactly as a tab would.
TEST_CASE("a rewind round-trips over the wire and the fork turn replaces the branch",
          "[session_service][rewind]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("one"));
    fixture.Script(testing::TextResponse("two"));
    fixture.Script(testing::TextResponse("edited reply"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "first")));
    REQUIRE(WaitForTurnCompleted(*stream));
    REQUIRE(stream->Write(ChatTurn(session_id, "second")));
    REQUIRE(WaitForTurnCompleted(*stream));
    // seqs: first=0, re=1, second=2, re=3.

    v1::ClientEvent rewind;
    rewind.set_session_id(session_id);
    rewind.mutable_rewind()->set_target_seq(2);
    REQUIRE(stream->Write(rewind));

    // The rewind's answer comes on the same stream. Read until it arrives,
    // failing on an error event -- silence here would hang the test.
    bool saw_rewound = false;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_session_rewound()) {
            saw_rewound = true;
            CHECK(event.session_rewound().truncated_to_seq() == 2);
            CHECK(event.session_rewound().active_last_seq() == 1);
            break;
        }
        REQUIRE_FALSE(event.has_error());
    }
    REQUIRE(saw_rewound);

    // THE FORK: the next turn reclaims the discarded branch and appends at
    // its seq.
    REQUIRE(stream->Write(ChatTurn(session_id, "edited")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    const auto page = fixture.db->GetMessagesPage(session_id, std::nullopt, 50);
    REQUIRE(page.messages.size() == 4);  // kept turn + fork turn (seed and reply)
    // The new seed continued the ACTIVE sequence: seq 2 is the edited prompt,
    // not the discarded "second".
    const auto seed_row = std::find_if(page.messages.begin(), page.messages.end(),
                                       [](const auto& stored) { return stored.seq == 2; });
    REQUIRE(seed_row != page.messages.end());
    const auto& seed = seed_row->message;
    const auto* text = std::get_if<llm::TextBlock>(&seed.content.front());
    REQUIRE(text != nullptr);
    CHECK(text->text == "edited");

    // And the fork turn ran on the truncated context: the kept prefix (2) plus
    // its own seed -- no trace of the discarded branch.
    REQUIRE(fixture.script->requests.size() == 3);
    const auto& sent = fixture.script->requests.back().messages;
    REQUIRE(sent.size() == 3);
    const auto* first_text = std::get_if<llm::TextBlock>(&sent[0].content.front());
    REQUIRE(first_text != nullptr);
    CHECK(first_text->text == "first");
}

TEST_CASE("a redo over the wire restores the rewound tail", "[session_service][rewind]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("one"));
    fixture.Script(testing::TextResponse("two"));
    fixture.Script(testing::TextResponse("back on the branch"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "first")));
    REQUIRE(WaitForTurnCompleted(*stream));
    REQUIRE(stream->Write(ChatTurn(session_id, "second")));
    REQUIRE(WaitForTurnCompleted(*stream));

    v1::ClientEvent rewind;
    rewind.set_session_id(session_id);
    rewind.mutable_rewind()->set_target_seq(2);
    REQUIRE(stream->Write(rewind));

    bool saw_rewound = false;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_session_rewound()) {
            saw_rewound = true;
            break;
        }
        REQUIRE_FALSE(event.has_error());
    }
    REQUIRE(saw_rewound);

    v1::ClientEvent redo;
    redo.set_session_id(session_id);
    redo.mutable_rewind()->set_redo(true);
    REQUIRE(stream->Write(redo));

    saw_rewound = false;
    while (stream->Read(&event)) {
        if (event.has_session_rewound()) {
            saw_rewound = true;
            CHECK(event.session_rewound().truncated_to_seq() == -1);
            CHECK(event.session_rewound().active_last_seq() == 3);
            break;
        }
        REQUIRE_FALSE(event.has_error());
    }
    REQUIRE(saw_rewound);

    // The restored branch serves the next turn in full.
    REQUIRE(stream->Write(ChatTurn(session_id, "continue")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    CHECK(fixture.db->GetMessagesPage(session_id, std::nullopt, 50).messages.size() == 6);
    REQUIRE(fixture.script->requests.size() == 3);
    CHECK(fixture.script->requests.back().messages.size() == 5);
}

TEST_CASE("an invalid rewind target is refused on the wire",
          "[session_service][rewind]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("one"));
    fixture.Script(testing::TextResponse("still here"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "first")));
    REQUIRE(WaitForTurnCompleted(*stream));
    // seq 1 is the assistant's reply, not a prompt to re-enter.

    v1::ClientEvent rewind;
    rewind.set_session_id(session_id);
    rewind.mutable_rewind()->set_target_seq(1);
    REQUIRE(stream->Write(rewind));

    bool saw_error = false;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_error()) {
            saw_error = true;
            CHECK(event.error().message().find("not an active user message") !=
                  std::string::npos);
            break;
        }
        REQUIRE_FALSE(event.has_session_rewound());
    }
    CHECK(saw_error);

    // The session survives a refused rewind and keeps accepting turns.
    REQUIRE(stream->Write(ChatTurn(session_id, "still here")));
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);
    CHECK(fixture.db->GetMessagesPage(session_id, std::nullopt, 50).messages.size() == 4);
}

// --- Signals (channels + cross-session) over the wire -----------------------

TEST_CASE("signals: an unknown selector refuses the session start",
          "[session_service][signals]") {
    ServiceFixture fixture;
    std::string register_error;
    REQUIRE(fixture.signal_router.RegisterExternalChannel(
        agent::ExternalChannel{"ci", false, {"build.completed"}}, nullptr, register_error));
    fixture.Start();

    auto create = [&](const std::string& selector) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_project_root((fixture.dir / "work").string());
        request.set_agent_preset("main");
        request.add_signals(selector);
        v1::CreateSessionResponse response;
        const auto status = fixture.stub->CreateSession(&context, request, &response);
        return status.error_code();
    };

    // Unknown channel.
    CHECK(create("nowhere/x") == grpc::StatusCode::INVALID_ARGUMENT);
    // Declared channel, undeclared signal: fail-loud config drift, at start.
    CHECK(create("ci/build.unknown") == grpc::StatusCode::INVALID_ARGUMENT);
    // Restricted channels subscribe per signal.
    CHECK(create("ci") == grpc::StatusCode::INVALID_ARGUMENT);
    // Declared, restricted, exact: fine.
    CHECK(create("ci/build.completed") == grpc::StatusCode::OK);
}

TEST_CASE("signals: a producer that throws refuses the start as an error, leaving nothing",
          "[session_service][signals][regression]") {
    // Producer code runs while the row exists: whatever it throws -- even
    // something that is no std::exception -- is the launch's error, and the
    // row is rolled back with it.
    struct Throwing final : agent::ExternalChannelSource {
        bool EnsureAlive(const std::string&, std::string&) override { throw 7; }
    } source;
    ServiceFixture fixture;
    std::string register_error;
    REQUIRE(fixture.signal_router.RegisterExternalChannel(
        agent::ExternalChannel{"ci", false, {"build.completed"}}, &source, register_error));
    fixture.Start();
    const auto sessions_before = fixture.db->ListSessions({}).size();

    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_project_root((fixture.dir / "work").string());
    request.set_agent_preset("main");
    request.add_signals("ci/build.completed");
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);

    CHECK(status.error_code() == grpc::StatusCode::INTERNAL);
    CHECK(fixture.db->ListSessions({}).size() == sessions_before);
}

TEST_CASE("signals: a subscribed session wakes and receives the message",
          "[session_service][signals]") {
    ServiceFixture fixture;
    fixture.Start();

    const std::string session_id = fixture.CreateSessionWithSignals({"sessions"});

    // Attach obligation: name the stream before any signal can arrive.
    grpc::ClientContext open_context;
    auto stream = fixture.stub->OpenSession(&open_context);
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach();
    REQUIRE(stream->Write(attach));

    // An in-process producer sends to this session; the session is idle and
    // must WAKE (subscriptions force wake_on_injection) and run a turn whose
    // user content is the provenance-wrapped signal.
    fixture.Script(testing::TextResponse("on it"));
    CHECK(fixture.signal_router.DeliverInternal("peer-session", session_id,
                                                "deploy finished, please verify") ==
          agent::SignalDelivery::kDelivered);
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    const auto page = fixture.db->GetMessagesPage(session_id, std::nullopt, 50);
    bool saw_signal = false;
    for (const auto& stored : page.messages) {
        for (const auto& block : stored.message.content) {
            if (auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text.find("deploy finished, please verify") != std::string::npos &&
                    text->text.find("<signal source=\"sessions\" from=\"peer-session\">") !=
                        std::string::npos) {
                    saw_signal = true;
                }
            }
        }
    }
    CHECK(saw_signal);
}

TEST_CASE("signals: no subscriber, no delivery -- and an extended channel passes every signal",
          "[session_service][signals]") {
    ServiceFixture fixture;
    std::string register_error;
    REQUIRE(fixture.signal_router.RegisterExternalChannel(
        agent::ExternalChannel{"reminder", true, {}}, nullptr, register_error));
    fixture.Start();

    // A session with NO subscriptions: nothing is delivered to it, even though
    // it is running.
    const std::string unsubscriber = fixture.CreateSession();
    fixture.Script(testing::TextResponse("ack"));

    // Channel-level subscription to an extended channel.
    const std::string subscriber = fixture.CreateSessionWithSignals({"reminder"});

    grpc::ClientContext open_context;
    auto stream = fixture.stub->OpenSession(&open_context);
    v1::ClientEvent attach;
    attach.set_session_id(subscriber);
    attach.mutable_attach();
    REQUIRE(stream->Write(attach));

    fixture.Script(testing::TextResponse("noted"));
    CHECK(fixture.signal_router.DeliverInternal("someone", unsubscriber,
                                                "you did not subscribe") ==
          agent::SignalDelivery::kNoSubscriber);
    // The EXTERNAL producer path (core.signals' ingress, what the MCP
    // channel transport feeds): an extended channel delivers any signal name.
    CHECK(fixture.signal_router.DeliverExternal("reminder", "any.thing", "extended passes", {}) ==
          agent::SignalDelivery::kDelivered);
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    const auto page = fixture.db->GetMessagesPage(subscriber, std::nullopt, 50);
    bool saw_extended = false;
    for (const auto& stored : page.messages) {
        for (const auto& block : stored.message.content) {
            if (auto* text = std::get_if<llm::TextBlock>(&block)) {
                if (text->text.find("extended passes") != std::string::npos) saw_extended = true;
            }
        }
    }
    CHECK(saw_extended);
}

// --- session management: links, retention, run records, groups -----------------

namespace {

v1::CreateSessionResponse CreateWith(ServiceFixture& fixture,
                                     const std::function<void(v1::CreateSessionRequest&)>& shape,
                                     grpc::Status* status_out = nullptr) {
    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_project_root((fixture.dir / "work").string());
    request.set_agent_preset("main");
    shape(request);
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);
    if (status_out != nullptr) {
        *status_out = status;
    } else {
        REQUIRE(status.ok());
    }
    return response;
}

v1::GroupSummary MakeGroup(ServiceFixture& fixture, const std::string& name,
                           const std::string& key = "", const std::string& retention = "") {
    grpc::ClientContext context;
    v1::CreateGroupRequest request;
    request.set_name(name);
    request.set_project_root((fixture.dir / "work").string());
    request.set_tool("minimal-review");
    request.set_idempotency_key(key);
    request.set_retention_class(retention);
    v1::CreateGroupResponse response;
    REQUIRE(fixture.stub->CreateGroup(&context, request, &response).ok());
    return response.group();
}

grpc::Status UpdateGroup(ServiceFixture& fixture, v1::UpdateGroupRequest request,
                         v1::GroupSummary* out = nullptr) {
    grpc::ClientContext context;
    request.mutable_group()->set_project_root((fixture.dir / "work").string());
    v1::GroupSummary response;
    const auto status = fixture.stub->UpdateGroup(&context, request, &response);
    if (out != nullptr) *out = response;
    return status;
}

std::string Canonical(const std::filesystem::path& path) {
    return path.lexically_normal().string();
}

}  // namespace

TEST_CASE("CreateSession: links, origin and the retention precedence",
          "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.Write("agents/node.md",
                  "---\nname: node\nmodel: main/test-model\nretention: scratch\n---\nNode.\n");
    fixture.Write("agents/typo.md",
                  "---\nname: typo\nmodel: main/test-model\nretention: nightly\n---\nTypo.\n");
    fixture.Start();
    const std::string launcher = fixture.CreateSession();

    SECTION("an interactive session defaults to keep, a headless one to default") {
        const auto tui = CreateWith(fixture, [](auto&) {});
        CHECK(tui.session().retention_class() == "keep");
        CHECK(tui.session().retention_source() == "default");
        CHECK(tui.session().origin() == "interactive");
        CHECK(tui.session().expires_at_unix_ms() == 0);
        const auto headless =
            CreateWith(fixture, [](auto& r) { r.set_origin(v1::SESSION_ORIGIN_HEADLESS); });
        CHECK(headless.session().retention_class() == "default");
        CHECK(headless.session().retention_source() == "default");
        CHECK(headless.session().origin() == "headless");
        CHECK(headless.session().expires_at_unix_ms() > 0);
        // The stored row, not just the answer.
        const auto stored = fixture.db->GetSession(headless.session().session_id());
        CHECK(stored->retention_class == std::optional<std::string>("default"));
        CHECK(stored->origin == "headless");
    }
    SECTION("a launched run gets the launched default and its link") {
        const auto run = CreateWith(fixture, [&](auto& r) {
            r.set_origin(v1::SESSION_ORIGIN_HEADLESS);
            r.set_launched_by_session_id(launcher);
        });
        CHECK(run.session().launched_by_session_id() == launcher);
        CHECK(run.session().retention_class() == "runs");
        CHECK(run.session().retention_source() == "default");
        CHECK(fixture.db->GetSession(run.session().session_id())->launched_by_session_id ==
              std::optional<std::string>(launcher));
    }
    SECTION("an unknown launch link is INVALID_ARGUMENT and leaves no row") {
        const auto before = fixture.db->ListSessions({}).size();
        grpc::Status status;
        CreateWith(fixture, [](auto& r) { r.set_launched_by_session_id("01NOSUCHSESSION"); },
                   &status);
        CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        CHECK(fixture.db->ListSessions({}).size() == before);
    }
    SECTION("flag > preset > group > default") {
        const auto preset = CreateWith(fixture, [](auto& r) { r.set_agent_preset("node"); });
        CHECK(preset.session().retention_class() == "scratch");
        CHECK(preset.session().retention_source() == "preset");
        const auto flag = CreateWith(fixture, [](auto& r) {
            r.set_agent_preset("node");
            r.set_retention_class("runs");
        });
        CHECK(flag.session().retention_class() == "runs");
        CHECK(flag.session().retention_source() == "flag");
        const auto group = MakeGroup(fixture, "nightly", "", "default");
        const auto member = CreateWith(fixture, [&](auto& r) {
            r.set_group(group.group_id());
            r.set_origin(v1::SESSION_ORIGIN_HEADLESS);
            r.set_launched_by_session_id(launcher);
        });
        CHECK(member.session().retention_class() == "default");
        CHECK(member.session().retention_source() == "group");
        const auto preset_over_group = CreateWith(fixture, [&](auto& r) {
            r.set_group(group.group_id());
            r.set_agent_preset("node");
        });
        CHECK(preset_over_group.session().retention_class() == "scratch");
        CHECK(preset_over_group.session().retention_source() == "preset");
    }
    SECTION("an unknown class from a flag or a preset refuses the start, leaving nothing") {
        const auto sessions_before = fixture.db->ListSessions({}).size();
        grpc::Status status;
        CreateWith(fixture, [](auto& r) { r.set_retention_class("forever"); }, &status);
        CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
        // A typo'd preset class with a new: group: the group made for the
        // session is rolled back with it.
        CreateWith(fixture,
                   [](auto& r) {
                       r.set_agent_preset("typo");
                       r.set_group("new:doomed");
                   },
                   &status);
        CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
        CHECK(status.error_message().find("nightly") != std::string::npos);
        CHECK(fixture.db->ListSessions({}).size() == sessions_before);
        CHECK(fixture.db->ListGroups(std::nullopt, true).empty());
    }
}

TEST_CASE("a project-local preset's retention is ignored", "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.Write("settings.json", nlohmann::json{{"default_agent_preset", "main"},
                                                  {"default_model", "main/test-model"},
                                                  {"project_local", {{"mode", "all"}}}}
                                       .dump());
    fixture.Write("work/.minimal/agents/local.md",
                  "---\nname: local\nmodel: main/test-model\nretention: scratch\n---\nLocal.\n");
    fixture.Start();
    const auto created = CreateWith(fixture, [](auto& r) { r.set_agent_preset("local"); });
    CHECK(created.session().retention_class() == "keep");
    CHECK(created.session().retention_source() == "default");
}

TEST_CASE("groups over the wire: new:, join, collisions, the session_created fields",
          "[session_service][groups]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto work = Canonical(fixture.dir / "work");

    const auto planner = CreateWith(fixture, [](auto& r) { r.set_group("new:review-main"); });
    CHECK(planner.session().group_name() == "review-main");
    CHECK(planner.session().group_project_root() == work);
    const std::string group_id = planner.session().group_id();
    REQUIRE_FALSE(group_id.empty());

    // A second new: with the same name collides and is suffixed.
    const auto second = CreateWith(fixture, [](auto& r) { r.set_group("new:review-main"); });
    CHECK(second.session().group_id() != group_id);
    CHECK(second.session().group_name().rfind("review-main-", 0) == 0);

    // Joining by bare name, by name@path and by ULID all land in the first.
    for (const std::string& ref : {std::string("review-main"), "review-main@" + work, group_id}) {
        const auto node = CreateWith(fixture, [&](auto& r) { r.set_group(ref); });
        CHECK(node.session().group_id() == group_id);
    }
    // No name: <preset>-<date>.
    const auto unnamed = CreateWith(fixture, [](auto& r) { r.set_group("new:"); });
    CHECK(unnamed.session().group_name().rfind("main-", 0) == 0);

    grpc::Status status;
    CreateWith(fixture, [](auto& r) { r.set_group("missing"); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CreateWith(fixture, [](auto& r) { r.set_group("new:Bad Name"); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);

    grpc::ClientContext context;
    v1::GroupRef ref;
    ref.set_ref("review-main");
    ref.set_project_root(work);
    v1::GroupSummary group;
    REQUIRE(fixture.stub->GetGroup(&context, ref, &group).ok());
    CHECK(group.member_count() == 4);
    CHECK(group.status() == "running");
}

namespace {

grpc::Status DeleteGroupRpc(ServiceFixture& fixture, const std::string& ref,
                            v1::DeleteGroupResponse* out = nullptr) {
    grpc::ClientContext context;
    v1::GroupRef request;
    request.set_ref(ref);
    request.set_project_root((fixture.dir / "work").string());
    v1::DeleteGroupResponse response;
    const auto status = fixture.stub->DeleteGroup(&context, request, &response);
    if (out != nullptr) *out = response;
    return status;
}

// A live child session of `parent`, registered as a spawn would leave it:
// owned by it while its (never submitted) task is pending.
std::shared_ptr<agent::Session> LiveSubagent(ServiceFixture& fixture, const std::string& parent,
                                             bool owned = true) {
    const auto row = fixture.db->CreateSession("", (fixture.dir / "work").string(), "main",
                                               std::nullopt, testing::ChildOf(parent));
    agent::SessionParams params;
    params.session_id = row.session_id;
    params.launched_by_session_id = parent;
    params.root_session_id = row.root_session_id.value_or("");
    params.depth = row.depth;
    if (owned) params.on_turn_finished = [](const agent::TurnResult&) {};
    params.agent_preset = "main";
    params.project_root = fixture.dir / "work";
    return fixture.sessions->Create(std::move(params));
}

}  // namespace

TEST_CASE("group create/rename/finish/add", "[session_service][groups]") {
    ServiceFixture fixture;
    fixture.Start();

    // Idempotent by key; a keyless create always makes a new group.
    grpc::ClientContext first_context;
    v1::CreateGroupRequest keyed_request;
    keyed_request.set_project_root((fixture.dir / "work").string());
    keyed_request.set_tool("minimal-review");
    keyed_request.set_idempotency_key("run-7");
    v1::CreateGroupResponse first;
    REQUIRE(fixture.stub->CreateGroup(&first_context, keyed_request, &first).ok());
    CHECK(first.created());
    CHECK(first.group().name().rfind("minimal-review-", 0) == 0);
    grpc::ClientContext retry_context;
    v1::CreateGroupResponse retry;
    REQUIRE(fixture.stub->CreateGroup(&retry_context, keyed_request, &retry).ok());
    CHECK_FALSE(retry.created());
    CHECK(retry.group().group_id() == first.group().group_id());
    CHECK(MakeGroup(fixture, "").group_id() != MakeGroup(fixture, "").group_id());

    const auto keyed = first.group();
    const auto taken = MakeGroup(fixture, "review-feature");
    v1::UpdateGroupRequest rename;
    rename.mutable_group()->set_ref(keyed.group_id());
    rename.set_name("review-feature");
    v1::GroupSummary renamed;
    REQUIRE(UpdateGroup(fixture, rename, &renamed).ok());
    CHECK(renamed.group_id() == keyed.group_id());
    // Taken by another group: the collision suffix, the other group untouched.
    CHECK(renamed.name().rfind("review-feature-", 0) == 0);
    CHECK(fixture.db->GetGroup(keyed.group_id())->name == renamed.name());
    CHECK(fixture.db->GetGroup(taken.group_id())->name == "review-feature");

    v1::UpdateGroupRequest finish;
    finish.mutable_group()->set_ref(renamed.name());
    finish.set_status("partial");
    finish.set_output_path("/tmp/report.md");
    REQUIRE(UpdateGroup(fixture, finish).ok());
    const auto stored = fixture.db->GetGroup(keyed.group_id());
    CHECK(stored->status == "partial");
    CHECK(stored->output_path == "/tmp/report.md");
    finish.set_status("done");
    CHECK(UpdateGroup(fixture, finish).error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(fixture.db->GetGroup(keyed.group_id())->status == "partial");

    // add: an ended session, a live one, one from another project.
    const auto group = MakeGroup(fixture, "batch", "", "runs");
    const std::string live = fixture.CreateSession();
    const std::string ended = fixture.CreateSession();
    fixture.sessions->Terminate(ended);
    std::filesystem::create_directories(fixture.dir / "other");
    const auto far = CreateWith(fixture, [&](auto& r) {
        r.set_project_root((fixture.dir / "other").string());
        r.set_retention_class("scratch");
    });
    const std::string other_group_member =
        CreateWith(fixture, [](auto& r) { r.set_group("new:elsewhere"); }).session().session_id();

    // A mixed batch: nothing is added, the offender is named.
    v1::UpdateGroupRequest mixed;
    mixed.mutable_group()->set_ref(group.group_id());
    mixed.add_add_session_ids(ended);
    mixed.add_add_session_ids(other_group_member);
    grpc::Status refused = UpdateGroup(fixture, mixed);
    CHECK(refused.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(refused.error_message().find(other_group_member) != std::string::npos);
    CHECK_FALSE(fixture.db->GetSession(ended)->group_id);

    v1::UpdateGroupRequest add;
    add.mutable_group()->set_ref(group.group_id());
    for (const auto& id : {live, ended, far.session().session_id()}) add.add_add_session_ids(id);
    v1::GroupSummary added;
    REQUIRE(UpdateGroup(fixture, add, &added).ok());
    CHECK(added.member_count() == 3);
    CHECK(added.live_count() == 2);  // live, and far (never attached, still open)
    for (const auto& id : {live, ended, far.session().session_id()}) {
        CHECK(fixture.db->GetSession(id)->group_id == std::optional<std::string>(group.group_id()));
    }
    // A default class follows the group's; a flag's class stays.
    CHECK(fixture.db->GetSession(ended)->retention_class == std::optional<std::string>("runs"));
    CHECK(fixture.db->GetSession(ended)->retention_source == "group");
    CHECK(fixture.db->GetSession(far.session().session_id())->retention_class ==
          std::optional<std::string>("scratch"));
}

TEST_CASE("DeleteGroup: refused whole while anything in it is live, then takes every member",
          "[session_service][groups][regression]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto group = MakeGroup(fixture, "batch");
    const std::string member =
        CreateWith(fixture, [&](auto& r) { r.set_group(group.group_id()); }).session().session_id();
    const std::string sub = LiveSubagent(fixture, member)->info().session_id;
    // A run the member launched, still live: under the member, so it goes too.
    const std::string run = CreateWith(fixture, [&](auto& r) {
                                r.set_launched_by_session_id(member);
                            }).session().session_id();
    fixture.sessions->Terminate(member);  // the member itself ended

    CHECK(DeleteGroupRpc(fixture, group.group_id()).error_code() ==
          grpc::StatusCode::FAILED_PRECONDITION);
    // Refused whole: every row stays, and the group is not left marked deleted.
    for (const auto& id : {member, sub, run}) CHECK(fixture.db->SessionExists(id));
    CHECK_FALSE(fixture.db->GetGroup(group.group_id())->deleted_at_unix_ms);

    fixture.sessions->Terminate(sub);
    fixture.sessions->Terminate(run);
    v1::DeleteGroupResponse deleted;
    REQUIRE(DeleteGroupRpc(fixture, group.group_id(), &deleted).ok());
    for (const auto& id : {member, sub, run}) CHECK_FALSE(fixture.db->SessionExists(id));
    CHECK(deleted.deleted_session_ids_size() == 3);
    const auto record = fixture.db->GetGroup(group.group_id());
    REQUIRE(record);
    CHECK(record->deleted_at_unix_ms);

    // Deleting again is harmless; a deleted group takes no changes or members.
    CHECK(DeleteGroupRpc(fixture, group.group_id()).ok());
    v1::UpdateGroupRequest finish;
    finish.mutable_group()->set_ref(group.group_id());
    finish.set_status("ok");
    CHECK(UpdateGroup(fixture, finish).error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    grpc::Status joined;
    CreateWith(fixture, [&](auto& r) { r.set_group(group.group_id()); }, &joined);
    CHECK(joined.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(DeleteGroupRpc(fixture, "no-such-group").error_code() == grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("a resume names its group: a member no-ops, another group is refused",
          "[session_service][groups]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto planner = CreateWith(fixture, [](auto& r) { r.set_group("new:review"); });
    const std::string id = planner.session().session_id();
    fixture.sessions->Terminate(id);
    const auto other = MakeGroup(fixture, "other");

    const auto resume = [&](const std::string& session_id,
                            const std::function<void(v1::CreateSessionRequest&)>& shape,
                            grpc::Status* status) {
        grpc::ClientContext context;
        v1::CreateSessionRequest request;
        request.set_session_id(session_id);
        shape(request);
        v1::CreateSessionResponse response;
        *status = fixture.stub->CreateSession(&context, request, &response);
        return response;
    };
    grpc::Status status;
    resume(id, [&](auto& r) { r.set_group(other.group_id()); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(status.error_message().find("one group") != std::string::npos);
    CHECK(fixture.db->GetSession(id)->group_id ==
          std::optional<std::string>(planner.session().group_id()));
    // Creation-only fields are refused, not ignored.
    resume(id, [](auto& r) { r.set_retention_class("keep"); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);

    const auto resumed = resume(id, [](auto& r) { r.set_group("review"); }, &status);
    REQUIRE(status.ok());
    CHECK(resumed.session().group_id() == planner.session().group_id());
    // The class never moves on a resume.
    CHECK(resumed.session().retention_class() == planner.session().retention_class());
    fixture.sessions->Terminate(id);

    // A child is no group member: refused before the session is opened, not
    // by the join after it.
    const std::string child = fixture.db
                                  ->CreateSession("", Canonical(fixture.dir / "work"), "main",
                                                  std::nullopt, testing::ChildOf(id))
                                  .session_id;
    resume(child, [](auto& r) { r.set_group("review"); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(status.error_message().find("is a child session") != std::string::npos);
    CHECK(fixture.sessions->Find(child) == nullptr);

    // A session in no group joins the named one -- but not a deleted one.
    const std::string loner = fixture.CreateSession();
    fixture.sessions->Terminate(loner);
    v1::DeleteGroupResponse ignored;
    const auto gone = MakeGroup(fixture, "gone");
    REQUIRE(DeleteGroupRpc(fixture, gone.group_id(), &ignored).ok());
    resume(loner, [&](auto& r) { r.set_group(gone.group_id()); }, &status);
    CHECK(status.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK_FALSE(fixture.db->GetSession(loner)->group_id);
    resume(loner, [&](auto& r) { r.set_group("other"); }, &status);
    REQUIRE(status.ok());
    CHECK(fixture.db->GetSession(loner)->group_id == std::optional<std::string>(other.group_id()));
}

TEST_CASE("a refused resume leaves the group membership as it was",
          "[session_service][groups][regression]") {
    // The join used to be written before the resume was validated: a bad
    // model, or the session being open, refused the resume with the session
    // already moved into the group.
    ServiceFixture fixture;
    fixture.Start();
    const std::string id = fixture.CreateSession();  // still open: the resume is refused
    const auto group = MakeGroup(fixture, "batch");
    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(id);
    request.set_group(group.group_id());
    request.set_model("main/no-such-model");
    v1::CreateSessionResponse response;
    const auto status = fixture.stub->CreateSession(&context, request, &response);
    CHECK_FALSE(status.ok());
    CHECK_FALSE(fixture.db->GetSession(id)->group_id);
}

TEST_CASE("a resume of a session whose group was deleted runs under no group",
          "[session_service][groups][regression]") {
    // The group's record and options were dropped but its id kept: the run
    // carried a group that every group lookup treats as absent.
    ServiceFixture fixture;
    fixture.Start();
    const auto member = CreateWith(fixture, [](auto& r) { r.set_group("new:gone"); });
    const std::string id = member.session().session_id();
    fixture.sessions->Terminate(id);
    REQUIRE(fixture.db->MarkGroupDeleted(member.session().group_id()));
    grpc::ClientContext context;
    v1::CreateSessionRequest request;
    request.set_session_id(id);
    v1::CreateSessionResponse response;
    REQUIRE(fixture.stub->CreateSession(&context, request, &response).ok());
    const auto live = fixture.sessions->Find(id);
    REQUIRE(live != nullptr);
    CHECK(live->group_id().empty());
}

TEST_CASE("a run record refuses resume and fork and pages as pruned",
          "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string id = fixture.CreateSession();
    fixture.db->AppendMessage(id, llm::Message{llm::Role::User, {llm::TextBlock{"hello"}}});
    fixture.sessions->Terminate(id);
    fixture.db->MarkPruned({id});
    fixture.db->PurgeTranscripts({id});
    const auto sessions_before = fixture.db->ListSessions({}).size();

    grpc::ClientContext resume_context;
    v1::CreateSessionRequest resume;
    resume.set_session_id(id);
    v1::CreateSessionResponse ignored;
    const auto resumed = fixture.stub->CreateSession(&resume_context, resume, &ignored);
    CHECK(resumed.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(resumed.error_message().find("pruned") != std::string::npos);
    CHECK(fixture.sessions->Find(id) == nullptr);

    grpc::ClientContext fork_context;
    v1::ForkSessionRequest fork;
    fork.set_source_session_id(id);
    v1::ForkSessionResponse forked;
    CHECK(fixture.stub->ForkSession(&fork_context, fork, &forked).error_code() ==
          grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(fixture.db->ListSessions({}).size() == sessions_before);  // no fork row minted

    grpc::ClientContext page_context;
    v1::GetMessagesRequest page;
    page.set_session_id(id);
    v1::GetMessagesResponse messages;
    REQUIRE(fixture.stub->GetMessages(&page_context, page, &messages).ok());
    CHECK(messages.pruned());
    CHECK(messages.messages_size() == 0);
}

TEST_CASE("a fork of an unknown session is NOT_FOUND, as a resume of one is",
          "[session_service][fork]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto sessions_before = fixture.db->ListSessions({}).size();

    grpc::ClientContext resume_context;
    v1::CreateSessionRequest resume;
    resume.set_session_id("no-such-session");
    v1::CreateSessionResponse ignored;
    CHECK(fixture.stub->CreateSession(&resume_context, resume, &ignored).error_code() ==
          grpc::StatusCode::NOT_FOUND);

    grpc::ClientContext fork_context;
    v1::ForkSessionRequest fork;
    fork.set_source_session_id("no-such-session");
    v1::ForkSessionResponse forked;
    const auto status = fixture.stub->ForkSession(&fork_context, fork, &forked);
    CHECK(status.error_code() == grpc::StatusCode::NOT_FOUND);
    CHECK(status.error_message().find("no-such-session") != std::string::npos);
    CHECK(fixture.db->ListSessions({}).size() == sessions_before);  // no fork row minted
}

TEST_CASE("UpdateSession sets a child session's own class and re-announces it on its tab",
          "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string id = fixture.CreateSession();
    const auto sub = LiveSubagent(fixture, id);
    const std::string sub_id = sub->info().session_id;

    // Bounded: a missing announcement fails the test instead of hanging it.
    grpc::ClientContext stream_context;
    stream_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
    auto stream = fixture.stub->OpenSession(&stream_context);
    v1::ClientEvent attach;
    attach.set_session_id(sub_id);
    attach.mutable_attach();
    REQUIRE(stream->Write(attach));
    v1::ServerEvent event;
    REQUIRE(stream->Read(&event));
    REQUIRE(event.has_session_metadata());
    // Given its root's class when it started, as source "inherited".
    CHECK(event.session_metadata().retention_class() == "keep");
    CHECK(event.session_metadata().retention_source() == "inherited");
    CHECK(event.session_metadata().retention_seconds() == -1);

    // Through the CHILD's id: its own class changes, not its root's.
    grpc::ClientContext context;
    v1::UpdateSessionRequest update;
    update.set_session_id(sub_id);
    update.set_retention_class("runs");
    v1::SessionSummary updated;
    REQUIRE(fixture.stub->UpdateSession(&context, update, &updated).ok());
    CHECK(updated.session_id() == sub_id);
    CHECK(updated.retention_class() == "runs");
    CHECK(updated.retention_source() == "user");
    CHECK(updated.expires_at_unix_ms() > 0);
    CHECK_FALSE(updated.retention_unknown());
    CHECK(fixture.db->GetSession(sub_id)->retention_class == std::optional<std::string>("runs"));
    CHECK(fixture.db->GetSession(id)->retention_class == std::optional<std::string>("keep"));
    bool announced = false;
    while (stream->Read(&event)) {
        if (event.has_session_metadata() && event.session_metadata().retention_class() == "runs") {
            CHECK(event.session_id() == sub_id);
            CHECK(event.session_metadata().retention_seconds() == 7 * 24 * 3600);
            announced = true;
            break;
        }
    }
    CHECK(announced);
    stream_context.TryCancel();

    const auto refused = [&](const std::string& session_id, const std::string& cls) {
        grpc::ClientContext refused_context;
        v1::UpdateSessionRequest request;
        request.set_session_id(session_id);
        request.set_retention_class(cls);
        v1::SessionSummary ignored;
        return fixture.stub->UpdateSession(&refused_context, request, &ignored).error_code();
    };
    CHECK(refused(id, "forever") == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(refused("01NOSUCHSESSION", "keep") == grpc::StatusCode::NOT_FOUND);
    const std::string recorded = fixture.CreateSession();
    fixture.sessions->Terminate(recorded);
    fixture.db->MarkPruned({recorded});
    CHECK(refused(recorded, "keep") == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(fixture.db->GetSession(sub_id)->retention_class == std::optional<std::string>("runs"));
}

TEST_CASE("a delete tells the plugins every session it took is gone for good",
          "[session_service][retention][session_deleted]") {
    ServiceFixture fixture;
    fixture.Start();
    struct Deleted final : agent::SessionObserver {
        std::mutex mu;
        std::set<std::string> ids;
        void OnSessionDeleted(const std::string& session_id) override {
            std::lock_guard lock(mu);
            ids.insert(session_id);
        }
    };
    auto deleted = std::make_shared<Deleted>();
    fixture.observers->Register(deleted);
    const std::string work = (fixture.dir / "work").string();
    const std::string parent = fixture.db->CreateSession("", work, "main").session_id;
    const std::string child =
        fixture.db->CreateSession("", work, "main", std::nullopt, testing::ChildOf(parent))
            .session_id;
    const std::string bystander = fixture.db->CreateSession("", work, "main").session_id;

    grpc::ClientContext context;
    v1::DeleteSessionRequest request;
    request.set_session_id(parent);
    v1::DeleteSessionResponse response;
    REQUIRE(fixture.stub->DeleteSession(&context, request, &response).ok());
    fixture.observers->WaitForIdleForTesting();
    std::lock_guard lock(deleted->mu);
    CHECK(deleted->ids == std::set<std::string>{parent, child});
    CHECK(deleted->ids.count(bystander) == 0);
}

TEST_CASE("delete takes launched runs and refuses while anything in the set is live",
          "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string launcher = fixture.CreateSession();
    const auto run = CreateWith(fixture, [&](auto& r) {
        r.set_origin(v1::SESSION_ORIGIN_HEADLESS);
        r.set_launched_by_session_id(launcher);
    });
    const std::string run_id = run.session().session_id();
    const auto delete_rpc = [&](const std::string& id, bool keep_launched,
                                v1::DeleteSessionResponse* out = nullptr) {
        grpc::ClientContext context;
        v1::DeleteSessionRequest request;
        request.set_session_id(id);
        request.set_keep_launched(keep_launched);
        v1::DeleteSessionResponse response;
        const auto status = fixture.stub->DeleteSession(&context, request, &response);
        if (out != nullptr) *out = response;
        return status;
    };
    fixture.sessions->Terminate(launcher);
    // The launched run is still live: the delete of its launcher is refused.
    const auto refused = delete_rpc(launcher, false);
    CHECK(refused.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(refused.error_message().find(run_id) != std::string::npos);
    CHECK(fixture.db->SessionExists(launcher));
    CHECK(fixture.db->SessionExists(run_id));

    // A live child session refuses it too -- one its launcher no longer owns
    // (its task done, a person in its tab): an owned one ends with its owner.
    const std::string other = fixture.CreateSession();
    const auto sub = LiveSubagent(fixture, other, /*owned=*/false);
    const auto owned_sub = LiveSubagent(fixture, other);
    fixture.sessions->Terminate(other);
    CHECK(fixture.sessions->Find(owned_sub->info().session_id) == nullptr);  // the cascade
    CHECK(fixture.sessions->Find(sub->info().session_id) != nullptr);
    CHECK(delete_rpc(other, false).error_code() == grpc::StatusCode::FAILED_PRECONDITION);
    CHECK(fixture.db->SessionExists(other));

    SECTION("keep_launched leaves the run, unlinked") {
        REQUIRE(delete_rpc(launcher, true).ok());
        CHECK_FALSE(fixture.db->SessionExists(launcher));
        const auto kept = fixture.db->GetSession(run_id);
        REQUIRE(kept);
        CHECK_FALSE(kept->launched_by_session_id);
    }
    SECTION("by default the run goes too") {
        fixture.sessions->Terminate(run_id);
        v1::DeleteSessionResponse response;
        REQUIRE(delete_rpc(launcher, false, &response).ok());
        CHECK_FALSE(fixture.db->SessionExists(launcher));
        CHECK_FALSE(fixture.db->SessionExists(run_id));
        const std::set<std::string> ids(response.deleted_session_ids().begin(),
                                        response.deleted_session_ids().end());
        CHECK(ids == std::set<std::string>{launcher, run_id});
    }
    CHECK(delete_rpc("01NOSUCHSESSION", false).error_code() == grpc::StatusCode::NOT_FOUND);
}

TEST_CASE("PruneSessions: a dry run reports and changes nothing; a real one purges",
          "[session_service][retention]") {
    ServiceFixture fixture;
    fixture.retention = config::RetentionSettings{};
    fixture.Start();
    // Past the startup pass, nothing wakes the sweeper in this test: the
    // responses below are the only passes.
    agent::RetentionSweeper* sweeper = fixture.sessions->retention_sweeper();
    REQUIRE(sweeper != nullptr);
    REQUIRE(testing::WaitForDeadline(5s, [&] { return sweeper->passes_completed() >= 1; }));
    const std::string work = (fixture.dir / "work").string();
    session::SessionLinks scratch;
    scratch.origin = "headless";
    scratch.retention_class = "scratch";
    scratch.retention_source = "flag";
    // Ended (never opened in this process) and expired.
    const auto ended = fixture.db->CreateSession("", work, "main", std::nullopt,
                                                 scratch);
    fixture.db->AppendMessage(ended.session_id,
                              llm::Message{llm::Role::User, {llm::TextBlock{"done"}}});
    // Open: expired by class, but live.
    const std::string open =
        CreateWith(fixture, [](auto& r) { r.set_retention_class("scratch"); }).session().session_id();
    fixture.db->AppendMessage(open, llm::Message{llm::Role::User, {llm::TextBlock{"working"}}});

    const auto prune = [&](bool dry_run, v1::PruneSessionsResponse* out) {
        grpc::ClientContext context;
        v1::PruneSessionsRequest request;
        request.set_project_root(work);
        request.set_dry_run(dry_run);
        return fixture.stub->PruneSessions(&context, request, out);
    };
    v1::PruneSessionsResponse dry;
    REQUIRE(prune(true, &dry).ok());
    CHECK(std::vector<std::string>(dry.purged_session_ids().begin(),
                                   dry.purged_session_ids().end()) ==
          std::vector<std::string>{ended.session_id});
    CHECK(std::find(dry.skipped_live_session_ids().begin(), dry.skipped_live_session_ids().end(),
                    open) != dry.skipped_live_session_ids().end());
    CHECK_FALSE(fixture.db->GetSession(ended.session_id)->pruned_at_unix_ms);
    CHECK(fixture.db->GetSession(ended.session_id)->message_count == 1);

    v1::PruneSessionsResponse real;
    REQUIRE(prune(false, &real).ok());
    CHECK(std::vector<std::string>(real.purged_session_ids().begin(),
                                   real.purged_session_ids().end()) ==
          std::vector<std::string>{ended.session_id});
    const auto record = fixture.db->GetSession(ended.session_id);
    CHECK(record->pruned_at_unix_ms);
    CHECK(record->message_count == 0);
    CHECK_FALSE(fixture.db->GetSession(open)->pruned_at_unix_ms);

    grpc::ClientContext bad_context;
    v1::PruneSessionsRequest bad;
    bad.set_project_root(work);
    bad.add_classes("forever");
    v1::PruneSessionsResponse ignored;
    CHECK(fixture.stub->PruneSessions(&bad_context, bad, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);

    // A relative root would match no session: refused, not an empty prune.
    grpc::ClientContext relative_context;
    v1::PruneSessionsRequest relative;
    relative.set_project_root("work");
    CHECK(fixture.stub->PruneSessions(&relative_context, relative, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
}

TEST_CASE("PruneSessions pages: each call is bounded and the token walks the rest once",
          "[session_service][retention][paging]") {
    // A manual prune used to run the whole backlog in one call and answer
    // every id in one response. Each call is one page now; a live unit is
    // skipped once, not on every page, and run records page the same way.
    ServiceFixture fixture;
    fixture.retention = config::RetentionSettings{};
    fixture.Start();
    agent::RetentionSweeper* sweeper = fixture.sessions->retention_sweeper();
    REQUIRE(sweeper != nullptr);
    REQUIRE(testing::WaitForDeadline(5s, [&] { return sweeper->passes_completed() >= 1; }));
    const std::string work = (fixture.dir / "work").string();
    session::SessionLinks scratch;
    scratch.origin = "headless";
    scratch.retention_class = "scratch";
    scratch.retention_source = "flag";
    std::set<std::string> ended;
    for (int i = 0; i < 5; ++i) {
        const auto row = fixture.db->CreateSession("", work, "main", std::nullopt, scratch);
        fixture.db->AppendMessage(row.session_id,
                                  llm::Message{llm::Role::User, {llm::TextBlock{"done"}}});
        ended.insert(row.session_id);
    }
    const std::string open =
        CreateWith(fixture, [](auto& r) { r.set_retention_class("scratch"); }).session().session_id();
    fixture.db->AppendMessage(open, llm::Message{llm::Role::User, {llm::TextBlock{"working"}}});

    struct Walk {
        std::vector<std::string> ids;   // purged or deleted, in page order
        std::vector<std::string> skipped;
        int pages = 0;
    };
    const auto walk = [&](bool dry_run, bool records) {
        Walk out;
        std::string token;
        do {
            grpc::ClientContext context;
            v1::PruneSessionsRequest request;
            request.set_project_root(work);
            request.set_dry_run(dry_run);
            request.set_records(records);
            request.set_limit(2);
            request.set_page_token(token);
            v1::PruneSessionsResponse page;
            REQUIRE(fixture.stub->PruneSessions(&context, request, &page).ok());
            CHECK(page.purged_session_ids_size() + page.deleted_session_ids_size() +
                      page.skipped_live_session_ids_size() <=
                  2);
            for (const auto& id : page.purged_session_ids()) out.ids.push_back(id);
            for (const auto& id : page.deleted_session_ids()) out.ids.push_back(id);
            for (const auto& id : page.skipped_live_session_ids()) out.skipped.push_back(id);
            ++out.pages;
            REQUIRE(out.pages < 10);
            token = page.next_page_token();
        } while (!token.empty());
        return out;
    };

    const Walk dry = walk(true, false);
    CHECK(std::set<std::string>(dry.ids.begin(), dry.ids.end()) == ended);
    CHECK(dry.ids.size() == ended.size());                       // each once
    CHECK(dry.skipped == std::vector<std::string>{open});        // once, not per page
    CHECK(dry.pages == 3);
    for (const auto& id : ended) CHECK_FALSE(fixture.db->GetSession(id)->pruned_at_unix_ms);

    const Walk real = walk(false, false);
    CHECK(std::set<std::string>(real.ids.begin(), real.ids.end()) == ended);
    for (const auto& id : ended) CHECK(fixture.db->GetSession(id)->pruned_at_unix_ms);

    const Walk records = walk(true, true);
    CHECK(std::set<std::string>(records.ids.begin(), records.ids.end()) == ended);
    CHECK(records.ids.size() == ended.size());

    // A records token is "<ms>:<id>"; anything else is refused, never read
    // as a cursor before every row (an empty page: "done").
    for (const char* token : {"not-a-token", ":01ID", "-1:01ID", "+5:01ID", "12x:01ID",
                              "99999999999999999999:01ID", "12:"}) {
        INFO(token);
        grpc::ClientContext bad_context;
        v1::PruneSessionsRequest bad;
        bad.set_project_root(work);
        bad.set_records(true);
        bad.set_page_token(token);
        v1::PruneSessionsResponse ignored;
        CHECK(fixture.stub->PruneSessions(&bad_context, bad, &ignored).error_code() ==
              grpc::StatusCode::INVALID_ARGUMENT);
    }
}

TEST_CASE("ListGroups pages by (last activity, id) and counts live members per page",
          "[session_service][groups][paging]") {
    // It returned every group ever created, with one member query per group
    // for its live count. A page now, with a cursor, and one query for the
    // page's live members.
    ServiceFixture fixture;
    fixture.Start();
    std::set<std::string> made;
    for (const char* name : {"one", "two", "three"}) made.insert(MakeGroup(fixture, name).group_id());
    const auto live_group = MakeGroup(fixture, "four");
    made.insert(live_group.group_id());
    const std::string live = fixture.CreateSession();
    v1::UpdateGroupRequest add;
    add.mutable_group()->set_ref(live_group.group_id());
    add.add_add_session_ids(live);
    REQUIRE(UpdateGroup(fixture, add).ok());

    std::vector<std::string> seen;
    int live_count = -1;
    v1::ListGroupsRequest request;
    request.set_project_root((fixture.dir / "work").string());
    request.set_limit(3);
    for (int pages = 0;; ++pages) {
        REQUIRE(pages < 5);
        grpc::ClientContext context;
        v1::ListGroupsResponse page;
        REQUIRE(fixture.stub->ListGroups(&context, request, &page).ok());
        CHECK(page.groups_size() <= 3);
        for (const auto& group : page.groups()) {
            seen.push_back(group.group_id());
            if (group.group_id() == live_group.group_id()) live_count = group.live_count();
        }
        if (!page.has_next_cursor()) break;
        request.set_before_last_activity(page.next_cursor().last_activity_unix_ms());
        request.set_before_id(page.next_cursor().group_id());
    }
    CHECK(seen.size() == made.size());
    CHECK(std::set<std::string>(seen.begin(), seen.end()) == made);
    CHECK(seen.front() == live_group.group_id());   // newest activity first
    CHECK(live_count == 1);

    grpc::ClientContext half_context;
    v1::ListGroupsRequest half;
    half.set_project_root((fixture.dir / "work").string());
    half.set_before_id(seen.front());
    v1::ListGroupsResponse ignored;
    CHECK(fixture.stub->ListGroups(&half_context, half, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);

    // A relative root matches nothing: refused, not an empty page.
    grpc::ClientContext relative_context;
    v1::ListGroupsRequest relative;
    relative.set_project_root("work");
    CHECK(fixture.stub->ListGroups(&relative_context, relative, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
}

// --- ListSessions: live state and the server-side filters (T1) ---------------

namespace {

// Polls `done` until it holds or a generous deadline passes (CI is slow).
template <typename Pred>
bool PollUntil(Pred done, std::chrono::milliseconds deadline = std::chrono::seconds(30)) {
    const auto until = std::chrono::steady_clock::now() + deadline;
    while (std::chrono::steady_clock::now() < until) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

v1::SessionSummary GetSummary(ServiceFixture& fixture, const std::string& id) {
    grpc::ClientContext context;
    v1::GetSessionRequest request;
    request.set_session_id(id);
    v1::SessionSummary summary;
    REQUIRE(fixture.stub->GetSession(&context, request, &summary).ok());
    return summary;
}

// Every page of `request` at `limit` rows, following next_cursor. Checks the
// paging contract on the way: every page but the last is full and carries a
// cursor naming its last row; the last carries none.
struct Walk {
    std::vector<std::string> ids;
    int pages = 0;
};
Walk WalkPages(ServiceFixture& fixture, v1::ListSessionsRequest request, int limit) {
    Walk walk;
    request.set_limit(limit);
    request.clear_before_updated_at();
    request.clear_before_id();
    for (;;) {
        grpc::ClientContext context;
        v1::ListSessionsResponse page;
        const auto status = fixture.stub->ListSessions(&context, request, &page);
        REQUIRE(status.ok());
        ++walk.pages;
        REQUIRE(walk.pages < 100);  // a cursor that never ends is the bug
        for (const auto& row : page.sessions()) walk.ids.push_back(row.session_id());
        if (!page.has_next_cursor()) break;
        REQUIRE(page.sessions_size() == limit);
        CHECK(page.next_cursor().session_id() == page.sessions(limit - 1).session_id());
        CHECK(page.next_cursor().updated_at_unix_ms() ==
              page.sessions(limit - 1).updated_at_unix_ms());
        request.set_before_updated_at(page.next_cursor().updated_at_unix_ms());
        request.set_before_id(page.next_cursor().session_id());
    }
    return walk;
}

std::set<std::string> AsSet(const std::vector<std::string>& ids) {
    return {ids.begin(), ids.end()};
}

}  // namespace

TEST_CASE("ListSessions reports each session's live state and pending prompt",
          "[session_service][list][live_state]") {
    // Deterministic by gates: the turn parks on its permission prompt
    // (WAITING), then inside a gated tool (RUNNING), then finishes (IDLE).
    std::atomic<bool> started{false};  // outlives the fixture's tool registry
    ServiceFixture fixture;
    // Never attached on purpose: the guard must not reap them mid-test.
    fixture.attach_guard = std::chrono::minutes(5);
    auto gate = std::make_unique<testing::GatedTool>("gate", started);
    auto* gate_ptr = gate.get();
    fixture.tools.Register(std::move(gate));
    // One shared script, consumed in order: the subagent's turn, then the
    // gated turn's two rounds.
    fixture.Script(testing::TextResponse("finished"));
    fixture.Script(testing::ToolUseResponse("call-1", "gate", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string idle_id = fixture.CreateSession();
    const std::string busy_id = fixture.CreateSession();
    const std::string stored_id =
        fixture.db->CreateSession("", (fixture.dir / "work").string(), "main")
            .session_id;

    // Ended: a subagent whose single turn finished, still open (a spawn's
    // completion hook is what makes the turn its last).
    const auto child_row = fixture.db->CreateSession("", (fixture.dir / "work").string(), "main",
                                                     std::nullopt, testing::ChildOf(idle_id));
    agent::SessionParams child_params;
    child_params.session_id = child_row.session_id;
    child_params.launched_by_session_id = idle_id;
    child_params.root_session_id = idle_id;
    child_params.depth = 1;
    child_params.agent_preset = "main";
    child_params.project_root = fixture.dir / "work";
    child_params.on_turn_finished = [](const agent::TurnResult&) {};
    const auto child = fixture.sessions->Create(std::move(child_params));
    const std::string ended_id = child_row.session_id;
    REQUIRE(child->SubmitSeededTurn("the task", "the-launcher"));

    const auto state_of = [&](const std::string& id) { return GetSummary(fixture, id).live_state(); };
    REQUIRE(PollUntil([&] { return state_of(ended_id) == v1::SESSION_LIVE_STATE_ENDED; }));
    CHECK(GetSummary(fixture, ended_id).is_live());  // still in the registry
    CHECK(state_of(idle_id) == v1::SESSION_LIVE_STATE_IDLE);
    CHECK(state_of(stored_id) == v1::SESSION_LIVE_STATE_NOT_LIVE);
    CHECK_FALSE(GetSummary(fixture, stored_id).is_live());

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(busy_id, "open the gate")));
    std::string request_id;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            request_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());

    // Waiting on the approval; the filter finds it, and only it.
    const auto waiting = GetSummary(fixture, busy_id);
    CHECK(waiting.live_state() == v1::SESSION_LIVE_STATE_WAITING);
    CHECK(waiting.pending_prompt_kind() == "permission");
    {
        v1::ListSessionsRequest request;
        request.set_include_all_dirs(true);
        request.add_live_states(v1::SESSION_LIVE_STATE_WAITING);
        const auto walk = WalkPages(fixture, request, 10);
        CHECK(walk.ids == std::vector<std::string>{busy_id});
    }

    v1::ClientEvent answer;
    answer.set_session_id(busy_id);
    answer.mutable_permission_response()->set_request_id(request_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));
    REQUIRE(PollUntil([&] { return started.load(std::memory_order_acquire); }));

    // Running inside the tool: no prompt open, the worker busy.
    const auto running = GetSummary(fixture, busy_id);
    CHECK(running.live_state() == v1::SESSION_LIVE_STATE_RUNNING);
    CHECK(running.pending_prompt_kind().empty());
    {
        // The listing agrees with GetSession, and the state filters split
        // the four sessions exactly.
        v1::ListSessionsRequest request;
        request.set_include_all_dirs(true);
        grpc::ClientContext list_context;
        v1::ListSessionsResponse all;
        REQUIRE(fixture.stub->ListSessions(&list_context, request, &all).ok());
        std::map<std::string, v1::SessionLiveState> listed;
        for (const auto& row : all.sessions()) listed[row.session_id()] = row.live_state();
        CHECK(listed[busy_id] == v1::SESSION_LIVE_STATE_RUNNING);
        CHECK(listed[idle_id] == v1::SESSION_LIVE_STATE_IDLE);
        CHECK(listed[ended_id] == v1::SESSION_LIVE_STATE_ENDED);
        CHECK(listed[stored_id] == v1::SESSION_LIVE_STATE_NOT_LIVE);

        const auto only = [&](v1::SessionLiveState state) {
            v1::ListSessionsRequest filtered;
            filtered.set_include_all_dirs(true);
            filtered.add_live_states(state);
            return WalkPages(fixture, filtered, 10).ids;
        };
        CHECK(only(v1::SESSION_LIVE_STATE_RUNNING) == std::vector<std::string>{busy_id});
        CHECK(only(v1::SESSION_LIVE_STATE_IDLE) == std::vector<std::string>{idle_id});
        CHECK(only(v1::SESSION_LIVE_STATE_ENDED) == std::vector<std::string>{ended_id});
        CHECK(only(v1::SESSION_LIVE_STATE_NOT_LIVE) == std::vector<std::string>{stored_id});
        CHECK(only(v1::SESSION_LIVE_STATE_WAITING).empty());
    }

    gate_ptr->Release();
    REQUIRE(WaitForTurnCompleted(*stream));
    CHECK(PollUntil([&] { return state_of(busy_id) == v1::SESSION_LIVE_STATE_IDLE; }));
    (void)DrainAndFinish(stream);
}

TEST_CASE("a finished child reads ENDED while idle, and RUNNING while a person's turn runs",
          "[session_service][list][live_state][subagent]") {
    // A child whose task has ended still runs what a person sends it: its
    // live state must say so while it works, and go back to ENDED after.
    std::atomic<bool> started{false};  // outlives the fixture's tool registry
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // never attached on purpose
    auto gate = std::make_unique<testing::GatedTool>("gate", started);
    auto* gate_ptr = gate.get();
    fixture.tools.Register(std::move(gate));
    fixture.Script(testing::TextResponse("finished"));  // the task
    fixture.Script(testing::ToolUseResponse("call-1", "gate", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));  // the person's turn
    fixture.Start();

    const std::string parent_id = fixture.CreateSession();
    const auto child_row = fixture.db->CreateSession("", (fixture.dir / "work").string(), "main",
                                                     std::nullopt, testing::ChildOf(parent_id));
    agent::SessionParams child_params;
    child_params.session_id = child_row.session_id;
    child_params.launched_by_session_id = parent_id;
    child_params.root_session_id = parent_id;
    child_params.depth = 1;
    child_params.agent_preset = "main";
    child_params.project_root = fixture.dir / "work";
    // No one answers a prompt here: the gate runs unasked.
    child_params.run_mode_override = tools::PermissionRunMode::Bypass;
    child_params.on_turn_finished = [](const agent::TurnResult&) {};
    const auto child = fixture.sessions->Create(std::move(child_params));
    const std::string child_id = child_row.session_id;
    const auto state_of = [&](const std::string& id) { return GetSummary(fixture, id).live_state(); };

    REQUIRE(child->SubmitSeededTurn("the task", "the-launcher"));
    REQUIRE(PollUntil([&] { return state_of(child_id) == v1::SESSION_LIVE_STATE_ENDED; }));

    REQUIRE(child->SubmitTurn("one more thing"));
    REQUIRE(PollUntil([&] { return started.load(std::memory_order_acquire); }));
    CHECK(state_of(child_id) == v1::SESSION_LIVE_STATE_RUNNING);

    gate_ptr->Release();
    CHECK(PollUntil([&] { return state_of(child_id) == v1::SESSION_LIVE_STATE_ENDED; }));
}

TEST_CASE("ListSessions filters children, outcomes and presets alone and together, paged",
          "[session_service][list][filters]") {
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // the live subagent is never attached
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    const std::string elsewhere = (fixture.dir / "elsewhere").string();
    auto& db = *fixture.db;

    // P's launched runs: two child sessions, two runs its process launched
    // (one in another project), and a live child session.
    const std::string parent = db.CreateSession("parent", work, "main").session_id;
    const std::string sub_done =
        db.CreateSession("", work, "main", std::nullopt, testing::ChildOf(parent)).session_id;
    const std::string sub_failed =
        db.CreateSession("", work, "explore", std::nullopt, testing::ChildOf(parent))
            .session_id;
    session::SessionLinks launched;
    launched.launched_by_session_id = parent;
    const std::string run_cut =
        db.CreateSession("run-cut", elsewhere, "explore", std::nullopt, launched)
            .session_id;
    const std::string run_none =
        db.CreateSession("run-none", work, "main", std::nullopt, launched).session_id;
    const std::string live_sub = LiveSubagent(fixture, parent)->info().session_id;
    db.RecordOutcome(sub_done, "end_turn", "", "");
    db.RecordOutcome(sub_failed, "end_turn", "tests failed", "");
    db.RecordOutcome(run_cut, "max_tokens", "", "");

    // Unrelated top-level rows, interleaved with the children in time so
    // the filters have rows to skip between matches.
    std::vector<std::string> explore_roots;
    std::vector<std::string> main_roots;
    for (int i = 0; i < 6; ++i) {
        explore_roots.push_back(db.CreateSession("e", work, "explore").session_id);
        main_roots.push_back(db.CreateSession("m", work, "main").session_id);
    }
    db.RecordOutcome(main_roots[0], "end_turn", "", "");
    db.RecordOutcome(explore_roots[0], "cancelled", "", "");
    // A failure wins over its stop reason: failed, never cut off.
    db.RecordOutcome(main_roots[1], "max_tokens", "ran out mid-fix", "");

    const auto children = [&] {
        v1::ListSessionsRequest request;
        request.set_children_of(parent);
        return request;
    };

    SECTION("children_of: both edges, across projects, paged") {
        const auto walk = WalkPages(fixture, children(), 2);
        CHECK(AsSet(walk.ids) ==
              std::set<std::string>{sub_done, sub_failed, run_cut, run_none, live_sub});
        CHECK(walk.ids.size() == 5);  // nothing twice across page boundaries
        CHECK(walk.pages == 3);
    }
    SECTION("agent_presets alone and with children_of") {
        auto request = children();
        request.add_agent_presets("explore");
        CHECK(AsSet(WalkPages(fixture, request, 1).ids) ==
              std::set<std::string>{sub_failed, run_cut});

        v1::ListSessionsRequest roots;
        roots.set_project_root(work);
        roots.set_roots_only(true);  // the child sessions fold under P
        roots.add_agent_presets("explore");
        const auto walk = WalkPages(fixture, roots, 2);
        CHECK(AsSet(walk.ids) == std::set<std::string>(explore_roots.begin(), explore_roots.end()));
        CHECK(walk.ids.size() == explore_roots.size());
        // Six rows at two a page: the third page is full and still the last.
        CHECK(walk.pages == 3);
    }
    SECTION("outcomes alone and with children_of") {
        auto request = children();
        request.add_outcomes(v1::SESSION_OUTCOME_FAILED);
        request.add_outcomes(v1::SESSION_OUTCOME_CUT_OFF);
        CHECK(AsSet(WalkPages(fixture, request, 1).ids) ==
              std::set<std::string>{sub_failed, run_cut});

        v1::ListSessionsRequest done;
        done.set_include_all_dirs(true);
        done.add_outcomes(v1::SESSION_OUTCOME_DONE);
        CHECK(AsSet(WalkPages(fixture, done, 1).ids) ==
              std::set<std::string>{sub_done, main_roots[0]});

        v1::ListSessionsRequest cut;
        cut.set_include_all_dirs(true);
        cut.add_outcomes(v1::SESSION_OUTCOME_CUT_OFF);
        CHECK(AsSet(WalkPages(fixture, cut, 5).ids) ==
              std::set<std::string>{run_cut, explore_roots[0]});

        v1::ListSessionsRequest failed;
        failed.set_include_all_dirs(true);
        failed.add_outcomes(v1::SESSION_OUTCOME_FAILED);
        CHECK(AsSet(WalkPages(fixture, failed, 5).ids) ==
              std::set<std::string>{main_roots[1], sub_failed});
    }
    SECTION("live_states with children_of") {
        auto live = children();
        live.add_live_states(v1::SESSION_LIVE_STATE_IDLE);
        CHECK(WalkPages(fixture, live, 2).ids == std::vector<std::string>{live_sub});

        auto stored = children();
        stored.add_live_states(v1::SESSION_LIVE_STATE_NOT_LIVE);
        const auto walk = WalkPages(fixture, stored, 3);
        CHECK(AsSet(walk.ids) == std::set<std::string>{sub_done, sub_failed, run_cut, run_none});
        CHECK(walk.pages == 2);
    }
    SECTION("every filter at once") {
        auto request = children();
        request.add_live_states(v1::SESSION_LIVE_STATE_NOT_LIVE);
        request.add_live_states(v1::SESSION_LIVE_STATE_IDLE);
        request.add_agent_presets("main");
        request.add_outcomes(v1::SESSION_OUTCOME_NONE);
        request.add_outcomes(v1::SESSION_OUTCOME_DONE);
        const auto walk = WalkPages(fixture, request, 1);
        CHECK(AsSet(walk.ids) == std::set<std::string>{sub_done, run_none, live_sub});
        CHECK(walk.pages == 3);

        request.clear_live_states();
        request.add_live_states(v1::SESSION_LIVE_STATE_RUNNING);
        CHECK(WalkPages(fixture, request, 1).ids.empty());
    }
}

TEST_CASE("ListSessions refuses an unspecified or empty filter value",
          "[session_service][list][filters]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto refused = [&](const std::function<void(v1::ListSessionsRequest&)>& set) {
        grpc::ClientContext context;
        v1::ListSessionsRequest request;
        request.set_include_all_dirs(true);
        set(request);
        v1::ListSessionsResponse response;
        return fixture.stub->ListSessions(&context, request, &response).error_code() ==
               grpc::StatusCode::INVALID_ARGUMENT;
    };
    CHECK(refused([](auto& r) { r.add_live_states(v1::SESSION_LIVE_STATE_UNSPECIFIED); }));
    CHECK(refused([](auto& r) { r.add_live_states(static_cast<v1::SessionLiveState>(99)); }));
    CHECK(refused([](auto& r) { r.add_outcomes(v1::SESSION_OUTCOME_UNSPECIFIED); }));
    CHECK(refused([](auto& r) { r.add_outcomes(static_cast<v1::SessionOutcome>(99)); }));
    CHECK(refused([](auto& r) { r.add_agent_presets(""); }));
}

TEST_CASE("a client plugin pages a session's children through ClientApi",
          "[session_service][list][client_plugins]") {
    // C9: SessionQuery carries children_of and the state filters to the
    // server, and the cursor back; no client-side scan.
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // the live subagent is never attached
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    const std::string parent =
        fixture.db->CreateSession("parent", work, "main").session_id;
    std::set<std::string> stored;
    for (int i = 0; i < 3; ++i) {
        stored.insert(
            fixture.db->CreateSession("", work, "main", std::nullopt, testing::ChildOf(parent))
                .session_id);
    }
    session::SessionLinks launched;
    launched.launched_by_session_id = parent;
    stored.insert(fixture.db
                      ->CreateSession("run", (fixture.dir / "other").string(),
                                      "explore", std::nullopt, launched)
                      .session_id);
    const std::string live = LiveSubagent(fixture, parent)->info().session_id;
    (void)fixture.db->CreateSession("unrelated", work, "main");

    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    const auto api = minimal::client::plugins::MakeHostClientApi(&client);
    const auto page_through = [&](minimal::client::plugins::ClientApi::SessionQuery query) {
        std::set<std::string> ids;
        query.limit = 2;
        bool ended = false;
        for (int pages = 0; pages < 10 && !ended; ++pages) {
            std::string error;
            const auto page = api->ListSessions(query, &error);
            REQUIRE(page.has_value());
            for (const auto& row : page->sessions()) ids.insert(row.session_id());
            ended = !page->has_next_cursor();
            query.before_updated_at = page->next_cursor().updated_at_unix_ms();
            query.before_id = page->next_cursor().session_id();
        }
        REQUIRE(ended);  // the listing ended on its own, not on the bound
        return ids;
    };

    minimal::client::plugins::ClientApi::SessionQuery query;
    query.children_of = parent;  // across projects without include_all_dirs
    auto everything = stored;
    everything.insert(live);
    CHECK(page_through(query) == everything);

    query.live_states = {v1::SESSION_LIVE_STATE_IDLE, v1::SESSION_LIVE_STATE_RUNNING,
                         v1::SESSION_LIVE_STATE_WAITING};
    CHECK(page_through(query) == std::set<std::string>{live});

    query.live_states.clear();
    query.agent_presets = {"explore"};
    CHECK(page_through(query).size() == 1);

    query.agent_presets.clear();
    query.outcomes = {v1::SESSION_OUTCOME_NONE};
    CHECK(page_through(query) == everything);
}

TEST_CASE("ListSessions pages a filtered listing exactly across updated_at ties",
          "[session_service][list][filters]") {
    // The cursor is a pair because updated_at alone is not unique: rows that
    // tie must still tile the pages exactly, with the filter skipping rows
    // between them. The store's timestamps are strictly monotonic, so the
    // ties are written in directly.
    ServiceFixture fixture;
    fixture.Start();
    const std::string work = (fixture.dir / "work").string();
    std::set<std::string> wanted;
    for (int i = 0; i < 5; ++i) {
        wanted.insert(fixture.db->CreateSession("w", work, "explore").session_id);
        (void)fixture.db->CreateSession("skip", work, "main");
    }
    {
        sqlite3* raw = nullptr;
        REQUIRE(sqlite3_open((fixture.dir / "sessions.db").string().c_str(), &raw) == SQLITE_OK);
        sqlite3_busy_timeout(raw, 30000);
        REQUIRE(sqlite3_exec(raw, "UPDATE sessions SET updated_at = 1000;", nullptr, nullptr,
                             nullptr) == SQLITE_OK);
        sqlite3_close(raw);
    }
    v1::ListSessionsRequest request;
    request.set_project_root(work);
    request.add_agent_presets("explore");
    for (const int limit : {1, 2, 5}) {
        const auto walk = WalkPages(fixture, request, limit);
        CHECK(walk.ids.size() == wanted.size());
        CHECK(AsSet(walk.ids) == wanted);
        CHECK(walk.pages == (static_cast<int>(wanted.size()) + limit - 1) / limit);
    }
}

TEST_CASE("group plugin options: stored, inherited by every member's run, overridden per run",
          "[session_service][groups][plugin_options]") {
    ServiceFixture fixture;
    auto gate = std::make_shared<OptionGate>();
    fixture.round_gates.SetAttribution("budget");
    fixture.round_gates.Register(gate);
    fixture.round_gates.ClearAttribution();
    fixture.Start();

    const auto create_group = [&](std::map<std::string, std::string> options,
                                  v1::CreateGroupResponse* out,
                                  const std::string& name = "research") {
        grpc::ClientContext context;
        v1::CreateGroupRequest request;
        request.set_name(name);
        request.set_project_root((fixture.dir / "work").string());
        request.mutable_plugin_options()->insert(options.begin(), options.end());
        return fixture.stub->CreateGroup(&context, request, out);
    };
    v1::CreateGroupResponse ignored;
    // Refused on a run's terms, and nothing is made.
    CHECK(create_group({{"nobody", R"({"a":1})"}}, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(create_group({{"budget", "[1]"}}, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(create_group({{"budget", R"({"a":null})"}}, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(create_group({{"budget", R"({"":1})"}}, &ignored).error_code() ==
          grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(fixture.db->ListGroups(std::nullopt, true).empty());
    // An empty object names nothing: left out, whoever it names.
    {
        v1::CreateGroupResponse empty;
        REQUIRE(create_group({{"nobody", "{}"}}, &empty, "empty").ok());
        CHECK(empty.group().plugin_options().empty());
    }

    v1::CreateGroupResponse made;
    REQUIRE(create_group({{"budget", R"({"group_max_usd":20,"label":"nightly"})"}}, &made).ok());
    const std::string group_id = made.group().group_id();
    REQUIRE(made.group().plugin_options().count("budget") == 1);
    CHECK(nlohmann::json::parse(made.group().plugin_options().at("budget")) ==
          nlohmann::json{{"group_max_usd", 20}, {"label", "nightly"}});

    const auto options_of = [&](const std::string& id) {
        const auto session = fixture.sessions->Find(id);
        REQUIRE(session);
        return session->run_options();
    };
    SECTION("a member's run inherits them; its own option for the same key wins") {
        const std::string plain =
            CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).session().session_id();
        CHECK(options_of(plain) ==
              nlohmann::json{{"budget", {{"group_max_usd", 20}, {"label", "nightly"}}}});
        const std::string own = CreateWith(fixture, [&](auto& r) {
                                    r.set_group(group_id);
                                    (*r.mutable_plugin_options())["budget"] = R"({"label":"mine"})";
                                }).session().session_id();
        CHECK(options_of(own) ==
              nlohmann::json{{"budget", {{"group_max_usd", 20}, {"label", "mine"}}}});
        // Not a member: nothing inherited.
        const std::string loner = fixture.CreateSession();
        CHECK(options_of(loner) == nlohmann::json::object());
    }
    SECTION("a change reaches runs started after it, and a resume") {
        const std::string before =
            CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).session().session_id();
        v1::UpdateGroupRequest change;
        change.mutable_group()->set_ref(group_id);
        (*change.mutable_plugin_options())["budget"] = R"({"group_max_usd":50,"label":null})";
        v1::GroupSummary changed;
        REQUIRE(UpdateGroup(fixture, change, &changed).ok());
        CHECK(nlohmann::json::parse(changed.plugin_options().at("budget")) ==
              nlohmann::json{{"group_max_usd", 50}});
        // A run already going keeps what it started with.
        CHECK(options_of(before) ==
              nlohmann::json{{"budget", {{"group_max_usd", 20}, {"label", "nightly"}}}});
        const std::string after =
            CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).session().session_id();
        CHECK(options_of(after) == nlohmann::json{{"budget", {{"group_max_usd", 50}}}});
        fixture.sessions->Terminate(before);
        grpc::ClientContext context;
        v1::CreateSessionRequest resume;
        resume.set_session_id(before);
        v1::CreateSessionResponse resumed;
        REQUIRE(fixture.stub->CreateSession(&context, resume, &resumed).ok());
        CHECK(options_of(before) == nlohmann::json{{"budget", {{"group_max_usd", 50}}}});
        // A change naming a plugin without a gate is refused, nothing applied.
        (*change.mutable_plugin_options())["nobody"] = R"({"x":1})";
        CHECK(UpdateGroup(fixture, change).error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    }
    SECTION("a resumed child of a member runs with its group's options") {
        // The child's row names no group (its unit's is derived from the
        // top on resume); its options must follow the group it lands in.
        const std::string member =
            CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).session().session_id();
        const std::string child =
            fixture.db
                ->CreateSession("", Canonical(fixture.dir / "work"), "main", std::nullopt,
                                testing::ChildOf(member))
                .session_id;
        REQUIRE_FALSE(fixture.db->GetSession(child)->group_id.has_value());
        REQUIRE(fixture.db->GetSession(child)->root_session_id == member);
        grpc::ClientContext context;
        v1::CreateSessionRequest resume;
        resume.set_session_id(child);
        v1::CreateSessionResponse resumed;
        REQUIRE(fixture.stub->CreateSession(&context, resume, &resumed).ok());
        CHECK(options_of(child) ==
              nlohmann::json{{"budget", {{"group_max_usd", 20}, {"label", "nightly"}}}});
    }
    SECTION("options for a plugin no longer loaded refuse a start, and stay removable") {
        // As if set while a "gone" plugin was loaded.
        REQUIRE(fixture.db->UpdateGroupPluginOptions(group_id, {{"gone", {{"cap", 1}}}}));
        grpc::Status refused;
        CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }, &refused);
        CHECK(refused.error_code() == grpc::StatusCode::FAILED_PRECONDITION);
        CHECK(refused.error_message().find("--unset gone.KEY") != std::string::npos);
        v1::UpdateGroupRequest unset;
        unset.mutable_group()->set_ref(group_id);
        (*unset.mutable_plugin_options())["gone"] = R"({"cap":null})";
        REQUIRE(UpdateGroup(fixture, unset).ok());
        CHECK_FALSE(fixture.db->GetGroup(group_id)->plugin_options.contains("gone"));
        CHECK(CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).has_session());
    }
    SECTION("a session joining on a resume inherits them too") {
        const std::string loner = fixture.CreateSession();
        fixture.sessions->Terminate(loner);
        grpc::ClientContext context;
        v1::CreateSessionRequest resume;
        resume.set_session_id(loner);
        resume.set_group(group_id);
        v1::CreateSessionResponse resumed;
        REQUIRE(fixture.stub->CreateSession(&context, resume, &resumed).ok());
        CHECK(options_of(loner) ==
              nlohmann::json{{"budget", {{"group_max_usd", 20}, {"label", "nightly"}}}});
    }
    SECTION("the options reach the plugin's gate") {
        v1::UpdateGroupRequest change;
        change.mutable_group()->set_ref(group_id);
        (*change.mutable_plugin_options())["budget"] = R"({"stop":true})";
        REQUIRE(UpdateGroup(fixture, change).ok());
        const std::string member =
            CreateWith(fixture, [&](auto& r) { r.set_group(group_id); }).session().session_id();
        grpc::ClientContext context;
        auto stream = fixture.stub->OpenSession(&context);
        REQUIRE(stream->Write(ChatTurn(member, "go")));
        v1::ServerEvent event;
        v1::StopReason stop = v1::STOP_REASON_UNSPECIFIED;
        while (stream->Read(&event)) {
            if (event.has_turn_completed()) {
                stop = event.turn_completed().stop_reason();
                break;
            }
        }
        (void)DrainAndFinish(stream);
        CHECK(stop == v1::STOP_REASON_GUARDED);
        CHECK(fixture.script->requests.empty());
    }
}

// --- WatchSessions: the status watch (T2) -------------------------------------

namespace {

// One WatchSessions call, read on the test's own thread. The deadline only
// bounds a test that would otherwise hang on a status that never comes.
struct WatchCall {
    grpc::ClientContext context;
    std::unique_ptr<grpc::ClientReader<v1::SessionStatusEvent>> reader;

    v1::SessionStatusEvent Read() {
        v1::SessionStatusEvent event;
        REQUIRE(reader->Read(&event));
        return event;
    }
    v1::SessionStatusSnapshot ReadSnapshot() {
        const auto event = Read();
        REQUIRE(event.has_snapshot());
        return event.snapshot();
    }
    // Reads statuses until one for `session_id` satisfies `done`; every
    // status read on the way must belong to `scope` (when given).
    template <typename Done>
    v1::SessionStatus ReadUntil(const std::string& session_id, Done done,
                                const std::set<std::string>* scope = nullptr) {
        for (;;) {
            const auto event = Read();
            REQUIRE(event.has_status());
            const auto& status = event.status();
            if (scope != nullptr) CHECK(scope->count(status.session_id()) == 1);
            if (status.session_id() == session_id && done(status)) return status;
        }
    }
};

std::unique_ptr<WatchCall> OpenWatch(ServiceFixture& fixture, const v1::WatchSessionsRequest& request) {
    auto call = std::make_unique<WatchCall>();
    call->context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
    call->reader = fixture.stub->WatchSessions(&call->context, request);
    return call;
}

v1::WatchSessionsRequest UnitScope(const std::string& root) {
    v1::WatchSessionsRequest request;
    request.set_root_session_id(root);
    return request;
}

v1::WatchSessionsRequest GroupScope(const std::string& group) {
    v1::WatchSessionsRequest request;
    request.set_group_id(group);
    return request;
}

std::map<std::string, v1::SessionStatus> ById(const v1::SessionStatusSnapshot& snapshot) {
    std::map<std::string, v1::SessionStatus> out;
    for (const auto& member : snapshot.members()) out[member.session_id()] = member;
    return out;
}

std::set<std::string> Keys(const std::map<std::string, v1::SessionStatus>& members) {
    std::set<std::string> keys;
    for (const auto& [id, status] : members) keys.insert(id);
    return keys;
}

}  // namespace

TEST_CASE("WatchSessions: a unit's snapshot, then each member's changes in order",
          "[session_service][watch]") {
    std::atomic<bool> started{false};  // outlives the fixture's tool registry
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // the child is never attached
    auto gate = std::make_unique<testing::GatedTool>("gate", started);
    auto* gate_ptr = gate.get();
    fixture.tools.Register(std::move(gate));
    fixture.Script(testing::ToolUseResponse("call-1", "gate", nlohmann::json::object()));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();

    const std::string root = fixture.CreateSession();
    const std::string child = LiveSubagent(fixture, root, /*owned=*/false)->info().session_id;
    const std::string sibling = LiveSubagent(fixture, root, /*owned=*/false)->info().session_id;
    const std::string other = fixture.CreateSession();
    (void)LiveSubagent(fixture, other, /*owned=*/false);
    const std::set<std::string> scope{root, child, sibling};

    auto watch = OpenWatch(fixture, UnitScope(root));
    const auto snapshot = ById(watch->ReadSnapshot());
    CHECK(Keys(snapshot) == scope);
    CHECK(snapshot.at(root).live_state() == v1::SESSION_LIVE_STATE_IDLE);
    CHECK(snapshot.at(root).depth() == 0);
    CHECK(snapshot.at(root).agent_preset() == "main");
    CHECK(snapshot.at(root).model() == "main/test-model");
    CHECK(snapshot.at(root).opened_at_unix_ms() > 0);
    CHECK(snapshot.at(child).root_session_id() == root);
    CHECK(snapshot.at(child).launched_by_session_id() == root);
    CHECK(snapshot.at(child).depth() == 1);
    // Its task done (it never had one): live, ENDED, as a listing says.
    CHECK(snapshot.at(child).live_state() == v1::SESSION_LIVE_STATE_ENDED);
    CHECK(snapshot.at(child).live_state() == GetSummary(fixture, child).live_state());

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(root, "open the gate")));
    std::string request_id;
    v1::ServerEvent event;
    while (stream->Read(&event)) {
        if (event.has_permission_request()) {
            request_id = event.permission_request().request_id();
            break;
        }
    }
    REQUIRE_FALSE(request_id.empty());

    // Waiting on the approval, and the watch names it -- without a stream
    // to the session, which this watch has none of.
    const auto waiting = watch->ReadUntil(
        root, [](const v1::SessionStatus& s) { return s.live_state() == v1::SESSION_LIVE_STATE_WAITING; },
        &scope);
    CHECK(waiting.pending_prompt_kind() == "permission");
    CHECK(waiting.pending_prompt_request_id() == request_id);

    v1::ClientEvent answer;
    answer.set_session_id(root);
    answer.mutable_permission_response()->set_request_id(request_id);
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));
    // Inside the gated tool: running, the prompt gone.
    const auto running = watch->ReadUntil(
        root, [](const v1::SessionStatus& s) { return s.live_state() == v1::SESSION_LIVE_STATE_RUNNING; },
        &scope);
    CHECK(running.pending_prompt_kind().empty());
    CHECK(running.pending_prompt_request_id().empty());

    gate_ptr->Release();
    REQUIRE(WaitForTurnCompleted(*stream));
    (void)watch->ReadUntil(
        root, [](const v1::SessionStatus& s) { return s.live_state() == v1::SESSION_LIVE_STATE_IDLE; },
        &scope);

    // Several changes come out in the order they happened. Two members that
    // change on nothing else: a member is queued once, at its FIRST change
    // since the watch last took, and read when taken, so the root -- whose
    // own idle edge (the worker's, after the turn's end the watch already
    // reported) may still hold a place -- would carry a later rename ahead
    // of an earlier one elsewhere. That coalescing is the hub's, pinned in
    // session_status_hub_test; here, the order reaches the wire.
    fixture.sessions->Find(sibling)->SetName("sibling first");
    fixture.sessions->Find(child)->SetName("child second");
    bool sibling_renamed = false;
    for (;;) {
        const auto next = watch->Read();
        REQUIRE(next.has_status());
        const auto& status = next.status();
        CHECK(scope.count(status.session_id()) == 1);
        if (status.session_id() == sibling && status.name() == "sibling first") {
            sibling_renamed = true;
        }
        if (status.session_id() == child && status.name() == "child second") break;
    }
    CHECK(sibling_renamed);

    // The session ending is a change too: NOT_LIVE, with when.
    fixture.sessions->Terminate(child);
    const auto ended = watch->ReadUntil(
        child, [](const v1::SessionStatus& s) { return s.ended_at_unix_ms() > 0; }, &scope);
    CHECK(ended.live_state() == v1::SESSION_LIVE_STATE_NOT_LIVE);
    CHECK(ended.agent_preset() == "main");  // the labels it ended with

    // A watch opened now still shows how it ended.
    auto late = OpenWatch(fixture, UnitScope(root));
    const auto late_snapshot = ById(late->ReadSnapshot());
    REQUIRE(late_snapshot.count(child) == 1);
    CHECK(late_snapshot.at(child).live_state() == v1::SESSION_LIVE_STATE_NOT_LIVE);
    CHECK(late_snapshot.at(child).ended_at_unix_ms() == ended.ended_at_unix_ms());
    late->context.TryCancel();
    watch->context.TryCancel();
    (void)late->reader->Finish();
    (void)watch->reader->Finish();
    (void)DrainAndFinish(stream);
}

TEST_CASE("WatchSessions: a group watch holds its members across projects and theirs, "
          "nothing else",
          "[session_service][watch][groups]") {
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // never attached on purpose
    std::filesystem::create_directories(fixture.dir / "other");
    fixture.Start();

    const auto group = MakeGroup(fixture, "batch");
    const std::string here =
        CreateWith(fixture, [&](auto& r) { r.set_group(group.group_id()); }).session().session_id();
    const std::string there = CreateWith(fixture, [&](auto& r) {
                                  r.set_group(group.group_id());
                                  r.set_project_root((fixture.dir / "other").string());
                              }).session().session_id();
    // Under a member, started without the group: in it through its unit.
    const std::string under = LiveSubagent(fixture, there, /*owned=*/false)->info().session_id;
    const std::string outsider = fixture.CreateSession();
    const std::set<std::string> scope{here, there, under};

    auto watch = OpenWatch(fixture, GroupScope(group.group_id()));
    const auto snapshot = ById(watch->ReadSnapshot());
    CHECK(Keys(snapshot) == scope);
    CHECK(snapshot.at(there).project_root() == (fixture.dir / "other").string());
    CHECK(snapshot.at(there).group_id() == group.group_id());
    CHECK(snapshot.at(under).root_session_id() == there);

    // The outsider changes first: had it reached the watch, it would come
    // before the member's change (ReadUntil checks every status's scope).
    fixture.sessions->Find(outsider)->SetName("not in the group");
    fixture.sessions->Find(under)->SetName("renamed under there");
    (void)watch->ReadUntil(
        under, [](const v1::SessionStatus& s) { return s.name() == "renamed under there"; },
        &scope);

    SECTION("a live session added to the group joins the watch") {
        v1::UpdateGroupRequest add;
        add.mutable_group()->set_ref(group.group_id());
        add.add_add_session_ids(outsider);
        REQUIRE(UpdateGroup(fixture, add).ok());
        const auto joined = watch->ReadUntil(
            outsider, [](const v1::SessionStatus&) { return true; });
        CHECK(joined.group_id() == group.group_id());
        CHECK(joined.name() == "not in the group");
    }
    watch->context.TryCancel();
    (void)watch->reader->Finish();
}

TEST_CASE("WatchSessions refuses a scope it cannot watch, naming why",
          "[session_service][watch]") {
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);
    fixture.Start();
    const std::string root = fixture.CreateSession();
    const std::string child = LiveSubagent(fixture, root)->info().session_id;

    const auto refusal = [&](const v1::WatchSessionsRequest& request) {
        auto call = OpenWatch(fixture, request);
        v1::SessionStatusEvent event;
        CHECK_FALSE(call->reader->Read(&event));
        return call->reader->Finish();
    };
    CHECK(refusal(v1::WatchSessionsRequest{}).error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(refusal(UnitScope("")).error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    const auto no_root = refusal(UnitScope("01NOSUCHSESSION"));
    CHECK(no_root.error_code() == grpc::StatusCode::NOT_FOUND);
    CHECK(no_root.error_message().find("01NOSUCHSESSION") != std::string::npos);
    CHECK(refusal(GroupScope("")).error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    const auto no_group = refusal(GroupScope("01NOSUCHGROUP"));
    CHECK(no_group.error_code() == grpc::StatusCode::NOT_FOUND);
    CHECK(no_group.error_message().find("01NOSUCHGROUP") != std::string::npos);
    // A deleted group took its members with it.
    const auto gone = MakeGroup(fixture, "gone");
    REQUIRE(DeleteGroupRpc(fixture, gone.group_id()).ok());
    CHECK(refusal(GroupScope(gone.group_id())).error_code() ==
          grpc::StatusCode::FAILED_PRECONDITION);
    // A child is watched through its unit's top, which the refusal names.
    const auto under = refusal(UnitScope(child));
    CHECK(under.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(under.error_message().find(root) != std::string::npos);
    // Refusals never open a watch.
    CHECK(fixture.sessions->status_hub().watcher_count() == 0);
}

TEST_CASE("WatchSessions: a watcher that falls behind gets one resync marker, then a fresh "
          "snapshot",
          "[session_service][watch]") {
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // the children are never attached
    // No room at all: the first change after the snapshot overflows it.
    fixture.status_limits.queue = 0;
    fixture.Start();
    const std::string root = fixture.CreateSession();
    const std::string a = LiveSubagent(fixture, root, /*owned=*/false)->info().session_id;
    const std::string b = LiveSubagent(fixture, root, /*owned=*/false)->info().session_id;

    auto watch = OpenWatch(fixture, UnitScope(root));
    CHECK(Keys(ById(watch->ReadSnapshot())) == std::set<std::string>{root, a, b});
    // One change, nothing else moving: one marker, then the whole scope
    // afresh -- the unchanged members too -- carrying the change.
    fixture.sessions->Find(a)->SetName("after the overflow");
    const auto marker = watch->Read();
    REQUIRE(marker.has_resync());
    CHECK(marker.resync().reason() == "overflow");
    const auto fresh = ById(watch->ReadSnapshot());
    CHECK(Keys(fresh) == std::set<std::string>{root, a, b});
    REQUIRE(fresh.count(a) == 1);
    CHECK(fresh.at(a).name() == "after the overflow");
    watch->context.TryCancel();
    (void)watch->reader->Finish();
}

TEST_CASE("WatchSessions: a watcher leaving mid-stream leaves the hub, and the sessions run on",
          "[session_service][watch]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("still here"));
    fixture.Start();
    const std::string root = fixture.CreateSession();
    const auto clients_before = fixture.service->attached_clients();

    auto watch = OpenWatch(fixture, UnitScope(root));
    (void)watch->ReadSnapshot();
    CHECK(fixture.sessions->status_hub().watcher_count() == 1);
    watch->context.TryCancel();
    CHECK(watch->reader->Finish().error_code() == grpc::StatusCode::CANCELLED);
    CHECK(PollUntil([&] { return fixture.sessions->status_hub().watcher_count() == 0; }));
    CHECK(PollUntil([&] { return fixture.service->attached_clients() == clients_before; }));

    // Its scope keeps changing with nobody watching.
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(root, "anyone?")));
    CHECK(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);
}

TEST_CASE("WatchSessions: a watcher that stops reading holds up neither the sessions nor "
          "another watcher",
          "[session_service][watch]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("ran anyway"));
    fixture.Start();
    const std::string root = fixture.CreateSession();

    auto stalled = OpenWatch(fixture, UnitScope(root));  // never read
    auto reading = OpenWatch(fixture, UnitScope(root));
    (void)reading->ReadSnapshot();
    // Far more than a stream's flow-control window of statuses: the stalled
    // watch's writer blocks, its hub queue holds the one member once.
    constexpr int kRenames = 3000;
    const auto session = fixture.sessions->Find(root);
    for (int i = 0; i < kRenames; ++i) session->SetName("rename-" + std::to_string(i));
    const std::string last = "rename-" + std::to_string(kRenames - 1);
    (void)reading->ReadUntil(root, [&](const v1::SessionStatus& s) { return s.name() == last; });

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(root, "still moving?")));
    CHECK(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);

    stalled->context.TryCancel();
    reading->context.TryCancel();
    (void)stalled->reader->Finish();
    (void)reading->reader->Finish();
    CHECK(PollUntil([&] { return fixture.sessions->status_hub().watcher_count() == 0; }));
}

TEST_CASE("ListSessions root_session_id lists one unit, across projects",
          "[session_service][list][watch]") {
    ServiceFixture fixture;
    fixture.attach_guard = std::chrono::minutes(5);  // never attached on purpose
    fixture.Start();
    const std::string other_project = (fixture.dir / "other").string();
    std::filesystem::create_directories(other_project);

    const std::string root = fixture.CreateSession();
    const std::string child = LiveSubagent(fixture, root, /*owned=*/false)->info().session_id;
    // Stored, and in another project: still the unit's.
    const std::string grandchild =
        fixture.db->CreateSession("", other_project, "main", std::nullopt, testing::ChildOf(child))
            .session_id;
    // Not the unit's: a run its process launched (its own unit), and another
    // unit's child.
    session::SessionLinks launched;
    launched.launched_by_session_id = root;
    const std::string run =
        fixture.db->CreateSession("run", (fixture.dir / "work").string(), "main", std::nullopt,
                                  launched)
            .session_id;
    const std::string stranger = fixture.CreateSession();
    (void)fixture.db->CreateSession("", (fixture.dir / "work").string(), "main", std::nullopt,
                                    testing::ChildOf(stranger));

    v1::ListSessionsRequest request;
    request.set_root_session_id(root);  // no project_root: a unit spans projects
    const auto unit = WalkPages(fixture, request, 1);
    CHECK(AsSet(unit.ids) == std::set<std::string>{root, child, grandchild});
    CHECK(unit.ids.size() == 3);
    CHECK(AsSet(unit.ids).count(run) == 0);

    // And with the other filters: the live part of the unit, the stored part.
    request.add_live_states(v1::SESSION_LIVE_STATE_NOT_LIVE);
    CHECK(WalkPages(fixture, request, 10).ids == std::vector<std::string>{grandchild});
    request.clear_live_states();
    request.add_live_states(v1::SESSION_LIVE_STATE_IDLE);
    request.add_live_states(v1::SESSION_LIVE_STATE_ENDED);
    CHECK(AsSet(WalkPages(fixture, request, 10).ids) == std::set<std::string>{root, child});

    // A session under another's top roots nothing: it lists only itself.
    v1::ListSessionsRequest under;
    under.set_root_session_id(child);
    CHECK(WalkPages(fixture, under, 10).ids == std::vector<std::string>{child});
}

TEST_CASE("preset display names ride beside the key: the preset list, the attach metadata "
          "and the watch",
          "[session_service][watch][display_name]") {
    ServiceFixture fixture;
    fixture.Write("agents/helper.md",
                  "---\nname: Helper Bot\nmodel: main/test-model\nplugins:\n"
                  "  tools-bash: {enabled_tools: [bash]}\n  tools-fs: {enabled_tools: [read]}\n"
                  "  test: {enabled_tools: [manual_tool, auto_tool]}\n---\nYou help.\n");
    fixture.Start();

    {
        grpc::ClientContext context;
        v1::ListAgentPresetsRequest request;
        v1::ListAgentPresetsResponse response;
        REQUIRE(fixture.stub->ListAgentPresets(&context, request, &response).ok());
        std::map<std::string, std::string> display;
        for (const auto& preset : response.presets()) display[preset.name()] = preset.display_name();
        CHECK(display["helper"] == "Helper Bot");
        CHECK(display["main"] == "main");
    }

    const std::string session_id =
        CreateWith(fixture, [](auto& r) { r.set_agent_preset("helper"); }).session().session_id();
    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent attach;
    attach.set_session_id(session_id);
    attach.mutable_attach();
    REQUIRE(stream->Write(attach));
    v1::ServerEvent event;
    REQUIRE(stream->Read(&event));
    REQUIRE(event.has_session_metadata());
    CHECK(event.session_metadata().agent_preset() == "helper");
    CHECK(event.session_metadata().agent_preset_display_name() == "Helper Bot");

    auto watch = OpenWatch(fixture, UnitScope(session_id));
    const auto snapshot = ById(watch->ReadSnapshot());
    REQUIRE(snapshot.count(session_id) == 1);
    CHECK(snapshot.at(session_id).agent_preset() == "helper");
    CHECK(snapshot.at(session_id).agent_preset_display_name() == "Helper Bot");
    watch->context.TryCancel();
    (void)watch->reader->Finish();
    (void)DrainAndFinish(stream);
}

TEST_CASE("SessionClient::Watch: each message to the callback until it stops; a refusal and "
          "a teardown sweep end it too",
          "[session_service][watch][client]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string root = fixture.CreateSession();
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));

    std::vector<v1::SessionStatusEvent> seen;
    grpc::Status status;
    auto outcome = client.Watch(
        UnitScope(root),
        [&](const v1::SessionStatusEvent& event) {
            seen.push_back(event);
            if (event.has_snapshot()) {
                fixture.sessions->Find(root)->SetName("seen by the client");
                return true;
            }
            // Done once the change arrived.
            return !(event.has_status() && event.status().name() == "seen by the client");
        },
        &status);
    CHECK(outcome == minimal::client::SubscribeOutcome::kCancelled);
    REQUIRE(seen.size() >= 2);
    REQUIRE(seen.front().has_snapshot());
    REQUIRE(seen.front().snapshot().members_size() == 1);
    CHECK(seen.front().snapshot().members(0).session_id() == root);
    REQUIRE(seen.back().has_status());
    CHECK(seen.back().status().session_id() == root);

    outcome = client.Watch(
        UnitScope("01NOSUCHSESSION"), [](const v1::SessionStatusEvent&) { return true; }, &status);
    CHECK(outcome == minimal::client::SubscribeOutcome::kError);
    CHECK(status.error_code() == grpc::StatusCode::NOT_FOUND);

    // A watch held on its own thread is unblocked by the client's teardown
    // sweep, like a plugin subscription.
    std::atomic<bool> snapshot_seen{false};
    minimal::client::SubscribeOutcome swept = minimal::client::SubscribeOutcome::kEnded;
    grpc::Status swept_status;
    std::thread watcher([&] {
        swept = client.Watch(
            UnitScope(root),
            [&](const v1::SessionStatusEvent&) {
                snapshot_seen.store(true, std::memory_order_release);
                return true;  // never stops on its own
            },
            &swept_status);
    });
    const bool started =
        PollUntil([&] { return snapshot_seen.load(std::memory_order_acquire); });
    client.CancelSubscriptions();  // whatever happened above: the join below must end
    watcher.join();
    CHECK(started);
    CHECK(swept == minimal::client::SubscribeOutcome::kError);
    CHECK(swept_status.error_code() == grpc::StatusCode::CANCELLED);
    CHECK(PollUntil([&] { return fixture.sessions->status_hub().watcher_count() == 0; }));
}

TEST_CASE("WatchSessions: a resumed child is in its unit top's group", "[session_service][watch][groups]") {
    ServiceFixture fixture;
    fixture.Start();
    const auto group = MakeGroup(fixture, "batch");
    const std::string member =
        CreateWith(fixture, [&](auto& r) { r.set_group(group.group_id()); }).session().session_id();
    // A stored child (its row records no group of its own), resumed on its own.
    const std::string child =
        fixture.db->CreateSession("", (fixture.dir / "work").string(), "main", std::nullopt,
                                  testing::ChildOf(member))
            .session_id;
    CHECK_FALSE(fixture.db->GetSession(child)->group_id.has_value());
    auto watch = OpenWatch(fixture, GroupScope(group.group_id()));
    CHECK(Keys(ById(watch->ReadSnapshot())) == std::set<std::string>{member});

    (void)CreateWith(fixture, [&](auto& r) {
        r.clear_project_root();
        r.clear_agent_preset();
        r.set_session_id(child);
    });
    const auto joined = watch->ReadUntil(child, [](const v1::SessionStatus&) { return true; });
    CHECK(joined.group_id() == group.group_id());
    CHECK(joined.root_session_id() == member);
    watch->context.TryCancel();
    (void)watch->reader->Finish();
}

// --- observer attach (Attach.mode) ----------------------------------------------

namespace {

v1::ClientEvent AttachAs(const std::string& session_id, v1::Attach::Mode mode) {
    v1::ClientEvent event;
    event.set_session_id(session_id);
    event.mutable_attach()->set_mode(mode);
    return event;
}

// Reads until an event `match` accepts, skipping the rest; false when the
// stream ends first.
template <typename Stream, typename Match>
bool ReadUntil(Stream& stream, Match match, v1::ServerEvent* found = nullptr) {
    v1::ServerEvent event;
    while (stream.Read(&event)) {
        if (match(event)) {
            if (found != nullptr) *found = event;
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("an observer's stream sees the session and has every write refused",
          "[session_service][observer]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("hi"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    grpc::ClientContext observer_context;
    auto observer = fixture.stub->OpenSession(&observer_context);
    REQUIRE(observer->Write(AttachAs(session_id, v1::Attach::OBSERVER)));
    v1::ServerEvent event;
    // A watcher is told it joined late, then gets the metadata a tab renders.
    REQUIRE(observer->Read(&event));
    CHECK(event.has_resync_required());
    REQUIRE(observer->Read(&event));
    CHECK(event.has_session_metadata());
    // Not a client a resume or the reaper waits for -- but a client of the
    // server's.
    CHECK_FALSE(session->has_subscribers());
    CHECK_FALSE(session->ever_attached());   // the attach guard's input: not met
    CHECK(fixture.service->attached_clients() == 1);

    // A turn: refused on this stream, by its request id, and never run.
    v1::ClientEvent turn = ChatTurn(session_id, "let me in");
    turn.mutable_chat_turn()->set_request_id("observer-turn");
    REQUIRE(observer->Write(turn));
    REQUIRE(observer->Read(&event));
    REQUIRE(event.has_error());
    CHECK(event.error().request_id() == "observer-turn");
    CHECK(event.error().message().find("watching") != std::string::npos);
    // A command: answered with an ERROR result under its request id.
    v1::ClientEvent command;
    command.set_session_id(session_id);
    command.mutable_command()->set_request_id("observer-cmd");
    command.mutable_command()->set_name("help");
    REQUIRE(observer->Write(command));
    REQUIRE(observer->Read(&event));
    REQUIRE(event.has_command_result());
    CHECK(event.command_result().request_id() == "observer-cmd");
    CHECK(event.command_result().status() == v1::COMMAND_STATUS_ERROR);
    // A core switch: likewise, under its own request id.
    v1::ClientEvent pick;
    pick.set_session_id(session_id);
    pick.mutable_set_model()->set_request_id("observer-model");
    pick.mutable_set_model()->set_model("main/test-model");
    REQUIRE(observer->Write(pick));
    REQUIRE(observer->Read(&event));
    REQUIRE(event.has_command_result());
    CHECK(event.command_result().request_id() == "observer-model");
    CHECK(event.command_result().status() == v1::COMMAND_STATUS_ERROR);
    // Ending the session is a driver's: refused, and the session stays.
    REQUIRE(observer->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
    REQUIRE(observer->Read(&event));
    CHECK(event.has_error());
    CHECK_FALSE(session->terminated());
    CHECK(fixture.db->LoadMessages(session_id).empty());

    // A driver's turn reaches the observer like any subscriber.
    grpc::ClientContext driver_context;
    auto driver = fixture.stub->OpenSession(&driver_context);
    REQUIRE(driver->Write(ChatTurn(session_id, "hello")));
    CHECK(WaitForTurnCompleted(*driver));
    CHECK(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_turn_completed(); }));

    (void)DrainAndFinish(driver);
    (void)DrainAndFinish(observer);
    CHECK_FALSE(session->terminated());
}

TEST_CASE("an attach that names no mode is a driver, as before modes",
          "[session_service][observer]") {
    ServiceFixture fixture;
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    v1::ClientEvent naming;
    naming.set_session_id(session_id);
    naming.mutable_attach();   // what every client before modes sends
    REQUIRE(stream->Write(naming));
    v1::ServerEvent event;
    REQUIRE(stream->Read(&event));
    CHECK(event.has_session_metadata());
    CHECK(session->has_subscribers());

    // Attached, so a resume is refused (the headless client attaches instead).
    grpc::ClientContext resume_context;
    v1::CreateSessionRequest resume;
    resume.set_session_id(session_id);
    v1::CreateSessionResponse response;
    CHECK(fixture.stub->CreateSession(&resume_context, resume, &response).error_code() ==
          grpc::StatusCode::ALREADY_EXISTS);
    (void)DrainAndFinish(stream);
}

TEST_CASE("an observer promoted by Attach{DRIVER} takes part in place",
          "[session_service][observer]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("promoted"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(AttachAs(session_id, v1::Attach::OBSERVER)));
    v1::ServerEvent event;
    REQUIRE(ReadUntil(*stream, [](const v1::ServerEvent& e) { return e.has_session_metadata(); }));
    CHECK_FALSE(session->has_subscribers());

    // The first input of a watching tab: the promotion, then the turn, on the
    // same stream.
    REQUIRE(stream->Write(AttachAs(session_id, v1::Attach::DRIVER)));
    REQUIRE(stream->Write(ChatTurn(session_id, "now I drive")));
    CHECK(WaitForTurnCompleted(*stream));
    CHECK(session->has_subscribers());
    CHECK(session->ever_attached());

    // A driver never becomes an observer again.
    REQUIRE(stream->Write(AttachAs(session_id, v1::Attach::OBSERVER)));
    REQUIRE(ReadUntil(*stream, [](const v1::ServerEvent& e) { return e.has_error(); }));
    CHECK(session->has_subscribers());
    (void)DrainAndFinish(stream);
}

TEST_CASE("an observer never blocks a resume, and follows the resumed session",
          "[session_service][observer][resume]") {
    ServiceFixture fixture;
    fixture.Script(testing::TextResponse("first"));
    fixture.Script(testing::TextResponse("second"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    // A finished run: one turn, its client gone.
    {
        grpc::ClientContext context;
        auto driver = fixture.stub->OpenSession(&context);
        REQUIRE(driver->Write(ChatTurn(session_id, "go")));
        REQUIRE(WaitForTurnCompleted(*driver));
        (void)DrainAndFinish(driver);
    }
    const auto first_instance = fixture.sessions->Find(session_id);
    REQUIRE(first_instance != nullptr);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return !first_instance->has_subscribers() && first_instance->idle();
    }));

    // Someone watches it.
    grpc::ClientContext observer_context;
    auto observer = fixture.stub->OpenSession(&observer_context);
    REQUIRE(observer->Write(AttachAs(session_id, v1::Attach::OBSERVER)));
    REQUIRE(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_session_metadata(); }));

    // The resume is not refused for the watcher: it releases and reopens.
    grpc::ClientContext resume_context;
    v1::CreateSessionRequest resume;
    resume.set_session_id(session_id);
    v1::CreateSessionResponse response;
    REQUIRE(fixture.stub->CreateSession(&resume_context, resume, &response).ok());
    const auto second_instance = fixture.sessions->Find(session_id);
    REQUIRE(second_instance != nullptr);
    CHECK(second_instance != first_instance);

    // The watcher's stream follows: told to resync ("resumed") and handed the
    // new instance's metadata -- the old instance's end never reaches it.
    v1::ServerEvent event;
    REQUIRE(ReadUntil(*observer, [](const v1::ServerEvent& e) {
        return e.has_resync_required() || e.has_session_ended();
    }, &event));
    REQUIRE(event.has_resync_required());
    CHECK(event.resync_required().reason() == "resumed");
    // Snapshot and all, as any resync: the transcript's end to refetch from.
    REQUIRE(event.resync_required().has_snapshot());
    CHECK(event.resync_required().snapshot().last_seq() >= 0);
    REQUIRE(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_session_metadata(); }));
    // Still a watcher there: the resumed instance has no driver.
    CHECK_FALSE(second_instance->has_subscribers());

    // ...and sees the resumed session's turn.
    grpc::ClientContext driver_context;
    auto driver = fixture.stub->OpenSession(&driver_context);
    REQUIRE(driver->Write(ChatTurn(session_id, "again")));
    CHECK(WaitForTurnCompleted(*driver));
    CHECK(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_turn_completed(); }));

    // A final end does reach it.
    REQUIRE(driver->Write(EndSession(session_id, v1::EndSession::TERMINATE)));
    CHECK(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_session_ended(); }));
    (void)DrainAndFinish(driver);
    (void)DrainAndFinish(observer);
}

TEST_CASE("an own_turn submission queues behind a running turn instead of steering into it",
          "[session_service][observer]") {
    ServiceFixture fixture;
    // No rule for the tool: the first turn parks on its permission prompt, so
    // "a turn is running" is a fact, not a race.
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("first done"));
    fixture.Script(testing::TextResponse("second done"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext context;
    auto stream = fixture.stub->OpenSession(&context);
    REQUIRE(stream->Write(ChatTurn(session_id, "first")));
    v1::ServerEvent prompt;
    REQUIRE(ReadUntil(*stream, [](const v1::ServerEvent& e) { return e.has_permission_request(); },
                      &prompt));

    v1::ClientEvent own = ChatTurn(session_id, "second");
    own.mutable_chat_turn()->set_request_id("mine");
    own.mutable_chat_turn()->set_own_turn(true);
    REQUIRE(stream->Write(own));
    v1::ServerEvent queued;
    REQUIRE(ReadUntil(*stream, [](const v1::ServerEvent& e) { return e.has_turn_queued(); },
                      &queued));
    CHECK(queued.turn_queued().request_id() == "mine");
    CHECK_FALSE(queued.turn_queued().steered());

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(prompt.permission_request().request_id());
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(stream->Write(answer));

    // Its own start and end, after the first turn's.
    REQUIRE(WaitForTurnCompleted(*stream));
    v1::ServerEvent started;
    REQUIRE(ReadUntil(*stream, [](const v1::ServerEvent& e) { return e.has_turn_started(); },
                      &started));
    CHECK(started.turn_started().turn_id() == queued.turn_queued().turn_id());
    CHECK(WaitForTurnCompleted(*stream));
    (void)DrainAndFinish(stream);
}

TEST_CASE("a cancel naming its turn, crossing that turn's end, never reaches another client's",
          "[session_service][cancel]") {
    // Two clients drive one session. The first one's turn ends and the
    // second one's runs before the first one's cancel lands: a cancel that
    // took "whatever runs" ended the other client's turn. Prompts are the
    // rendezvous, and a barrier on the first stream says its cancel was
    // read: the losing order, every time, with no timing.
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("first done"));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("second done"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext first_context;
    auto first = fixture.stub->OpenSession(&first_context);
    v1::ClientEvent mine = ChatTurn(session_id, "first");
    mine.mutable_chat_turn()->set_request_id("first");
    REQUIRE(first->Write(mine));
    std::uint64_t first_id = 0;
    v1::ServerEvent prompt;
    REQUIRE(ReadUntil(*first, [&](const v1::ServerEvent& e) {
        if (e.has_turn_queued() && e.turn_queued().request_id() == "first") {
            first_id = e.turn_queued().turn_id();
        }
        return e.has_permission_request();
    }, &prompt));
    REQUIRE(first_id != 0);

    grpc::ClientContext second_context;
    auto second = fixture.stub->OpenSession(&second_context);
    v1::ClientEvent theirs = ChatTurn(session_id, "second");
    theirs.mutable_chat_turn()->set_request_id("second");
    theirs.mutable_chat_turn()->set_own_turn(true);
    REQUIRE(second->Write(theirs));
    v1::ServerEvent queued;
    REQUIRE(ReadUntil(*second, [](const v1::ServerEvent& e) {
        return e.has_turn_queued() && e.turn_queued().request_id() == "second";
    }, &queued));
    const std::uint64_t second_id = queued.turn_queued().turn_id();

    // The first turn ends; the second one's runs, parked on its prompt.
    const auto allow = [&](const v1::ServerEvent& asked) {
        v1::ClientEvent answer;
        answer.set_session_id(session_id);
        answer.mutable_permission_response()->set_request_id(
            asked.permission_request().request_id());
        answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
        return answer;
    };
    REQUIRE(first->Write(allow(prompt)));
    REQUIRE(WaitForTurnCompleted(*first));
    v1::ServerEvent second_prompt;
    REQUIRE(ReadUntil(*first, [](const v1::ServerEvent& e) { return e.has_permission_request(); },
                      &second_prompt));

    // The first client's cancel, for its own turn -- over by now.
    v1::ClientEvent cancel;
    cancel.set_session_id(session_id);
    cancel.mutable_cancel()->set_turn_id(first_id);
    cancel.mutable_cancel()->set_include_queued(true);
    REQUIRE(first->Write(cancel));
    // The barrier: a stream's events are read in order, so this one's
    // answer means the cancel before it was handled.
    v1::ClientEvent barrier;
    barrier.set_session_id(session_id);
    barrier.mutable_cancel_queued_turn()->set_turn_id(second_id + 1000);
    REQUIRE(first->Write(barrier));
    REQUIRE(ReadUntil(*first, [&](const v1::ServerEvent& e) {
        return e.has_turn_canceled() && e.turn_canceled().turn_id() == second_id + 1000;
    }));

    // The second client's turn is still its own to answer, and runs out.
    REQUIRE(second->Write(allow(second_prompt)));
    REQUIRE(ReadUntil(*second, [&](const v1::ServerEvent& e) {
        return e.has_turn_started() && e.turn_started().turn_id() == second_id;
    }));
    v1::ServerEvent done;
    REQUIRE(ReadUntil(*second, [](const v1::ServerEvent& e) { return e.has_turn_completed(); },
                      &done));
    CHECK(done.turn_completed().stop_reason() == v1::STOP_REASON_END_TURN);
    (void)DrainAndFinish(first);
    (void)DrainAndFinish(second);
}

namespace {

// Two clients on one session for the cancel-scope tests: the TUI-like one
// whose turn runs, parked on its permission prompt, and the headless one
// (`minimal run --resume`) whose own turn queues behind it.
using DriverStream = grpc::ClientReaderWriter<v1::ClientEvent, v1::ServerEvent>;

struct TwoDrivers {
    explicit TwoDrivers(ServiceFixture& fixture, bool with_ids) : with_ids(with_ids) {
        session_id = fixture.CreateSession();
        tui = fixture.stub->OpenSession(&tui_context);
        headless = fixture.stub->OpenSession(&headless_context);
    }

    // The TUI's turn, run until its prompt parks it; its id from TurnQueued.
    void StartTuiTurn() {
        v1::ClientEvent turn = ChatTurn(session_id, "tui turn");
        if (with_ids) turn.mutable_chat_turn()->set_request_id("tui");
        REQUIRE(tui->Write(turn));
        REQUIRE(ReadUntil(*tui, [&](const v1::ServerEvent& e) {
            if (e.has_turn_queued() && e.turn_queued().text() == "tui turn") {
                tui_id = e.turn_queued().turn_id();
            }
            return e.has_permission_request();
        }));
        REQUIRE(tui_id != 0);
    }

    // A message on `stream`, queued or steered behind the running turn; its id.
    std::uint64_t Queue(DriverStream& stream, const std::string& text, bool own_turn) {
        v1::ClientEvent turn = ChatTurn(session_id, text);
        if (with_ids) turn.mutable_chat_turn()->set_request_id(text);
        turn.mutable_chat_turn()->set_own_turn(own_turn);
        REQUIRE(stream.Write(turn));
        v1::ServerEvent queued;
        REQUIRE(ReadUntil(stream, [&](const v1::ServerEvent& e) {
            return e.has_turn_queued() && e.turn_queued().text() == text;
        }, &queued));
        return queued.turn_queued().turn_id();
    }

    // The TUI's Esc: a cancel with include_queued (naming the TUI's turn when
    // the client sends ids), then a barrier -- a stream's events are read in
    // order, so the barrier's answer means the cancel was handled. Every
    // TurnCanceledEvent the TUI's stream saw up to there, by id.
    std::vector<std::uint64_t> Escape() {
        v1::ClientEvent cancel;
        cancel.set_session_id(session_id);
        if (with_ids) cancel.mutable_cancel()->set_turn_id(tui_id);
        cancel.mutable_cancel()->set_include_queued(true);
        REQUIRE(tui->Write(cancel));
        constexpr std::uint64_t kNoSuchTurn = 1000;
        v1::ClientEvent barrier;
        barrier.set_session_id(session_id);
        barrier.mutable_cancel_queued_turn()->set_turn_id(kNoSuchTurn);
        REQUIRE(tui->Write(barrier));
        std::vector<std::uint64_t> withdrawn;
        REQUIRE(ReadUntil(*tui, [&](const v1::ServerEvent& e) {
            if (!e.has_turn_canceled()) return false;
            if (e.turn_canceled().turn_id() == kNoSuchTurn) return true;
            if (e.turn_canceled().removed()) withdrawn.push_back(e.turn_canceled().turn_id());
            return false;
        }));
        return withdrawn;
    }

    // The headless client's view: its turn starts, not withdrawn first (which
    // ends the read: a withdrawn turn never starts), and runs out.
    void HeadlessTurnRuns(std::uint64_t turn_id) {
        v1::ServerEvent fate;
        REQUIRE(ReadUntil(*headless, [&](const v1::ServerEvent& e) {
            return (e.has_turn_canceled() && e.turn_canceled().turn_id() == turn_id) ||
                   (e.has_turn_started() && e.turn_started().turn_id() == turn_id);
        }, &fate));
        REQUIRE(fate.has_turn_started());
        v1::ServerEvent done;
        REQUIRE(ReadUntil(*headless, [](const v1::ServerEvent& e) { return e.has_turn_completed(); },
                          &done));
        CHECK(done.turn_completed().stop_reason() == v1::STOP_REASON_END_TURN);
    }

    bool with_ids;
    std::string session_id;
    grpc::ClientContext tui_context;
    grpc::ClientContext headless_context;
    std::unique_ptr<DriverStream> tui;
    std::unique_ptr<DriverStream> headless;
    std::uint64_t tui_id = 0;
};

}  // namespace

TEST_CASE("the TUI's Esc withdraws its own queued messages and leaves another client's turn",
          "[session_service][cancel]") {
    // A headless run queued behind the TUI's turn died of the TUI user's Esc:
    // include_queued flushed every queued turn. Now it takes the cancelling
    // stream's own -- here a steered message and a queued turn -- and the
    // other client's turn stays queued and runs.
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("headless done"));
    fixture.Start();
    TwoDrivers drivers(fixture, /*with_ids=*/true);

    drivers.StartTuiTurn();
    const auto headless_id = drivers.Queue(*drivers.headless, "headless turn", /*own_turn=*/true);
    const auto steered_id = drivers.Queue(*drivers.tui, "tui steer", /*own_turn=*/false);
    const auto queued_id = drivers.Queue(*drivers.tui, "tui queued", /*own_turn=*/true);

    auto withdrawn = drivers.Escape();
    std::sort(withdrawn.begin(), withdrawn.end());
    CHECK(withdrawn == std::vector<std::uint64_t>{steered_id, queued_id});

    drivers.HeadlessTurnRuns(headless_id);
    (void)DrainAndFinish(drivers.tui);
    (void)DrainAndFinish(drivers.headless);
}

TEST_CASE("an old client's Esc, with no ids, still flushes only its own queued turns",
          "[session_service][cancel]") {
    // A client that names neither its turns nor its cancel: the cancel is for
    // whatever runs, as documented, and its flush is still scoped by the
    // stream it came on -- the server knows that without any id.
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("headless done"));
    fixture.Start();
    TwoDrivers drivers(fixture, /*with_ids=*/false);

    drivers.StartTuiTurn();
    const auto headless_id = drivers.Queue(*drivers.headless, "headless turn", /*own_turn=*/true);
    const auto mine_id = drivers.Queue(*drivers.tui, "tui queued", /*own_turn=*/false);

    CHECK(drivers.Escape() == std::vector<std::uint64_t>{mine_id});
    drivers.HeadlessTurnRuns(headless_id);
    (void)DrainAndFinish(drivers.tui);
    (void)DrainAndFinish(drivers.headless);
}

TEST_CASE("another client's message steered into the cancelled turn runs as a turn of its own",
          "[session_service][cancel]") {
    // The TUI's Esc leaves the other client's steered message staged; the
    // cancelled turn's unwinding would have drained it into its history,
    // unanswered. It runs next instead, as its own turn.
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("steer answered"));
    fixture.Start();
    TwoDrivers drivers(fixture, /*with_ids=*/true);

    drivers.StartTuiTurn();
    const auto steered_id = drivers.Queue(*drivers.headless, "their steer", /*own_turn=*/false);

    CHECK(drivers.Escape().empty());
    drivers.HeadlessTurnRuns(steered_id);
    (void)DrainAndFinish(drivers.tui);
    (void)DrainAndFinish(drivers.headless);
}

TEST_CASE("a turn another client's /-command submitted stays queued through the TUI's Esc",
          "[session_service][cancel]") {
    // A prompt shorthand's turn is its client's, though the command, not the
    // stream, submits it: the TUI's flush leaves it.
    ServiceFixture fixture;
    fixture.commands.Register(std::make_unique<InterpolatingShorthand>());
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("first done"));
    fixture.Script(testing::ToolUseResponse("call-2", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("review done"));
    fixture.Start();
    TwoDrivers drivers(fixture, /*with_ids=*/true);

    // The TUI's first turn runs; the other client's command queues behind
    // it, and the TUI's second turn behind that.
    drivers.StartTuiTurn();
    v1::ServerEvent first_prompt;
    {
        v1::ClientEvent invocation;
        invocation.set_session_id(drivers.session_id);
        invocation.mutable_command()->set_request_id("cmd-review");
        invocation.mutable_command()->set_name("review");
        invocation.mutable_command()->mutable_args()->add_positional("login");
        REQUIRE(drivers.headless->Write(invocation));
        // Replayed to the new stream: the prompt the TUI's turn is parked on.
        REQUIRE(ReadUntil(*drivers.headless,
                          [](const v1::ServerEvent& e) { return e.has_permission_request(); },
                          &first_prompt));
        // A barrier: its answer means the command before it was queued. Not
        // Escape's id: this answer reaches the TUI's stream too.
        constexpr std::uint64_t kNoSuchTurn = 2000;
        v1::ClientEvent barrier;
        barrier.set_session_id(drivers.session_id);
        barrier.mutable_cancel_queued_turn()->set_turn_id(kNoSuchTurn);
        REQUIRE(drivers.headless->Write(barrier));
        REQUIRE(ReadUntil(*drivers.headless, [](const v1::ServerEvent& e) {
            return e.has_turn_canceled() && e.turn_canceled().turn_id() == kNoSuchTurn;
        }));
    }
    const auto second_id = drivers.Queue(*drivers.tui, "tui second", /*own_turn=*/true);

    // The first turn ends; the command runs and queues its turn; the TUI's
    // second turn runs, parked on its prompt.
    v1::ClientEvent allow;
    allow.set_session_id(drivers.session_id);
    allow.mutable_permission_response()->set_request_id(
        first_prompt.permission_request().request_id());
    allow.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(drivers.tui->Write(allow));
    std::uint64_t review_id = 0;
    REQUIRE(ReadUntil(*drivers.headless, [&](const v1::ServerEvent& e) {
        if (e.has_turn_queued() && e.turn_queued().text() == "review note: login") {
            review_id = e.turn_queued().turn_id();
        }
        return review_id != 0;
    }));
    REQUIRE(ReadUntil(*drivers.tui, [&](const v1::ServerEvent& e) {
        return e.has_turn_started() && e.turn_started().turn_id() == second_id;
    }));
    REQUIRE(ReadUntil(*drivers.tui,
                      [](const v1::ServerEvent& e) { return e.has_permission_request(); }));

    drivers.tui_id = second_id;
    CHECK(drivers.Escape().empty());
    drivers.HeadlessTurnRuns(review_id);
    (void)DrainAndFinish(drivers.tui);
    (void)DrainAndFinish(drivers.headless);
}

TEST_CASE("an observer attaching mid-turn is told a turn runs, with the snapshot to refetch from",
          "[session_service][observer]") {
    // The TUI's mid-turn attach retires the stale tail of a turn it joined
    // late only from a late-attach notice carrying turn_in_flight AND a
    // snapshot (last_seq): an observer's notice must carry both, as a
    // driver's does.
    ServiceFixture fixture;
    fixture.tools.Register(std::make_unique<testing::FakeTool>("bash", "ran"));
    fixture.Script(testing::ToolUseResponse("call-1", "bash", {{"command", "make"}}));
    fixture.Script(testing::TextResponse("done"));
    fixture.Start();
    const std::string session_id = fixture.CreateSession();

    grpc::ClientContext driver_context;
    auto driver = fixture.stub->OpenSession(&driver_context);
    REQUIRE(driver->Write(ChatTurn(session_id, "build it")));
    v1::ServerEvent prompt;
    REQUIRE(ReadUntil(*driver, [](const v1::ServerEvent& e) { return e.has_permission_request(); },
                      &prompt));

    grpc::ClientContext observer_context;
    auto observer = fixture.stub->OpenSession(&observer_context);
    REQUIRE(observer->Write(AttachAs(session_id, v1::Attach::OBSERVER)));
    v1::ServerEvent notice;
    REQUIRE(observer->Read(&notice));
    REQUIRE(notice.has_resync_required());
    CHECK(notice.resync_required().reason() == "late_attach");
    REQUIRE(notice.resync_required().has_turn_in_flight());
    CHECK(notice.resync_required().turn_in_flight());
    REQUIRE(notice.resync_required().has_snapshot());
    // The turn's rows so far are stored: the snapshot points at the last.
    const auto stored = fixture.db->LoadMessages(session_id);
    REQUIRE_FALSE(stored.empty());
    CHECK(notice.resync_required().snapshot().last_seq() == stored.back().seq);
    // The open prompt is listed (and replayed) for display.
    const auto& open = notice.resync_required().snapshot().open_prompts();
    CHECK(std::find(open.begin(), open.end(), prompt.permission_request().request_id()) !=
          open.end());

    v1::ClientEvent answer;
    answer.set_session_id(session_id);
    answer.mutable_permission_response()->set_request_id(prompt.permission_request().request_id());
    answer.mutable_permission_response()->set_decision(v1::PERMISSION_DECISION_ALLOW);
    REQUIRE(driver->Write(answer));
    CHECK(WaitForTurnCompleted(*driver));
    CHECK(ReadUntil(*observer, [](const v1::ServerEvent& e) { return e.has_turn_completed(); }));
    (void)DrainAndFinish(driver);
    (void)DrainAndFinish(observer);
}

TEST_CASE("a catalog refresh moves the generation clients hear, and live sessions take the limits",
          "[session_service][presence][fluid_metadata]") {
    ServiceFixture fixture;
    fixture.Write("providers.json",
                  R"({"providers":{"disc":{"backend":"fake","url":"http://disc/v1",
                      "discover":true}}})");
    fixture.Write("settings.json", R"({"default_agent_preset":"main",
                                       "default_model":"disc/served"})");
    fixture.Write("agents/main.md", "---\nname: main\nmodel: disc/served\n---\nYou help.\n");
    fixture.watch_catalog = true;
    fixture.Start();
    std::mutex served_mtx;
    std::int64_t served_window = 8192;
    std::vector<std::string> served = {"served"};
    fixture.catalog->SetDiscoveryHook([&](const std::string&, const llm::ProviderConfig&) {
        std::lock_guard<std::mutex> lock(served_mtx);
        config::DiscoveryOutcome outcome;
        outcome.catalog_present = true;
        outcome.ok = true;
        for (const auto& id : served) {
            outcome.models.push_back(
                llm::DiscoveredModel{id, served_window, nlohmann::json::object(), std::nullopt});
        }
        return outcome;
    });
    (void)fixture.catalog->RefreshDiscovery();  // the startup warm-up
    REQUIRE(fixture.catalog_watch->WaitSettledForTesting(30s));
    const std::uint64_t warm = fixture.catalog_watch->generation();
    CHECK(warm > 0);  // the warm-up listed a model the cold list had not

    const std::string session_id = fixture.CreateSession();
    const auto session = fixture.sessions->Find(session_id);
    REQUIRE(session != nullptr);
    REQUIRE(session->preset_snapshot().context_window_tokens == 8192);

    // What a client's presence stream hears.
    std::mutex heard_mtx;
    std::vector<v1::PresenceEvent> heard;
    minimal::client::SessionClient client(rpc::SocketTarget(fixture.socket));
    client.SetPresenceListener([&](const v1::PresenceEvent& event) {
        std::lock_guard<std::mutex> lock(heard_mtx);
        heard.push_back(event);
    });
    REQUIRE(client.HoldServer(30s).ok());
    const auto last_heard = [&] {
        std::lock_guard<std::mutex> lock(heard_mtx);
        return heard.empty() ? v1::PresenceEvent{} : heard.back();
    };
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        std::lock_guard<std::mutex> lock(heard_mtx);
        return !heard.empty();
    }));
    CHECK(last_heard().model_catalog_generation() == warm);
    CHECK(last_heard().model_metadata_fetches().empty());

    // A fetch runs: the client hears its name -- other background work it
    // does not.
    auto other = fixture.pending_tasks.Begin("fixture: something else");
    auto fetch = fixture.pending_tasks.Begin("fixture: model listing",
                                             lifetime::PendingTaskKind::kModelMetadata);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return last_heard().model_metadata_fetches_size() == 1;
    }));
    CHECK(last_heard().model_metadata_fetches(0) == "fixture: model listing");

    // It lands: a larger window and a new model.
    {
        std::lock_guard<std::mutex> lock(served_mtx);
        served_window = 32768;
        served.push_back("newcomer");
    }
    (void)fixture.catalog->RefreshDiscovery();
    fetch.reset();
    REQUIRE(fixture.catalog_watch->WaitSettledForTesting(30s));
    const std::uint64_t moved = fixture.catalog_watch->generation();
    CHECK(moved > warm);
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        const auto event = last_heard();
        return event.model_metadata_fetches().empty() &&
               event.model_catalog_generation() == moved;
    }));
    // The client re-fetches the list itself.
    const auto list = client.ListModels({});
    REQUIRE(list.status.ok());
    REQUIRE(list.response.models_size() == 2);
    CHECK(list.response.models(0).ref() == "disc/newcomer");
    CHECK(list.response.models(1).context_window_tokens() == 32768);
    // The idle session took its model's new window.
    REQUIRE(testing::WaitForDeadline(30s, [&] {
        return session->preset_snapshot().context_window_tokens == 32768;
    }));
    CHECK(session->preset_snapshot().model_ref.str() == "disc/served");

    // A fetch that changed nothing moves nothing.
    auto idle_fetch = fixture.pending_tasks.Begin("fixture: catalog refresh",
                                                  lifetime::PendingTaskKind::kModelMetadata);
    idle_fetch.reset();
    other.reset();
    REQUIRE(fixture.catalog_watch->WaitSettledForTesting(30s));
    CHECK(fixture.catalog_watch->generation() == moved);
}
