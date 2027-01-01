#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "minimal/llm/json_policy.hpp"
#include "minimal/mcp/mcp_connection.hpp"
#include "../plugins/server/mcp/policy.hpp"
#include "support/deadline.hpp"
#include "support/fake_http_mcp_server.hpp"

// An in-process streamable-http SERVER fixture (vcpkg cpp-httplib).
#include <httplib.h>

using minimal::mcp::McpCallOutcome;
using minimal::mcp::McpConnection;
using minimal::mcp::McpEndpoint;
using minimal::mcp::McpLimits;
using minimal::mcp::McpTransport;
using minimal::testing::RunInBackground;

namespace {

constexpr const char* kFakeServer = MINIMAL_MCP_FAKE_SERVER;

McpEndpoint StdioEndpoint(const std::string& mode) {
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Stdio;
    endpoint.argv = {std::string(kFakeServer), std::string(mode)};
    return endpoint;
}

// A connection whose background jobs must finish; used for the happy paths.
std::unique_ptr<McpConnection> OpenStdio(const std::string& mode,
                                         McpLimits timeouts = {std::chrono::seconds(10),
                                                                 std::chrono::seconds(10)}) {
    McpConnection::Failure error;
    auto connection = McpConnection::Open(StdioEndpoint(mode), timeouts, "test", "0.0.1", error);
    if (!connection) FAIL(error.message);
    return connection;
}

}  // namespace

// A hand-framed HTTP server whose reason to exist is counting ACCEPTED
// CONNECTIONS -- the witness for connection reuse, which httplib cannot
// expose. Speaks the same plain-JSON MCP script (initialize, notification,
// tools/list) with keep-alive semantics: HTTP/1.1, no Connection: close, one
// response per request, several requests per connection.
class CountingRawHttpServer {
public:
    CountingRawHttpServer() {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listener_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        REQUIRE(::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listener_, 4) == 0);
        // Non-blocking: an accept() after poll() said "readable" must still
        // not block if the connection went away in between.
        REQUIRE(::fcntl(listener_, F_SETFL, ::fcntl(listener_, F_GETFL) | O_NONBLOCK) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);

        thread_ = std::thread([this] { AcceptLoop(); });
    }

    // Stops the thread and joins it BEFORE any descriptor closes. Its waits
    // are all poll() slices that check stop_, so the join is bounded however
    // the client left its keep-alive connection: the old blocking read() on a
    // connection the client never closed (and a close() racing a blocked
    // accept()) once hung this destructor -- and the suite -- in the kernel.
    ~CountingRawHttpServer() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        ::close(listener_);
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }
    int connections() const { return connections_; }

private:
    // How long one wait slice lasts, and how long the thread waits for
    // anything at all before giving up on its own.
    static constexpr int kSliceMs = 50;
    static constexpr auto kIdleLimit = std::chrono::seconds(30);

    // Waits until `fd` is readable. False on stop, on the idle limit, or on
    // a poll error -- the caller then abandons the connection.
    bool WaitReadable(int fd) const {
        const auto give_up = std::chrono::steady_clock::now() + kIdleLimit;
        while (!stop_ && std::chrono::steady_clock::now() < give_up) {
            pollfd waiting{fd, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, kSliceMs);
            if (ready > 0) return true;
            if (ready < 0 && errno != EINTR) return false;
        }
        return false;
    }

    // One read, never blocking past WaitReadable's bound.
    ssize_t ReadSome(int fd, char* buffer, std::size_t size) const {
        if (!WaitReadable(fd)) return -1;
        return ::read(fd, buffer, size);
    }

    void ReadFull(int fd, std::string& data, std::size_t want) const {
        char buffer[4096];
        while (data.size() < want) {
            const ssize_t n = ReadSome(fd, buffer, sizeof(buffer));
            if (n <= 0) return;
            data.append(buffer, static_cast<std::size_t>(n));
        }
    }

    // Reads one request (headers + Content-Length body) off the connection.
    bool ReadRequest(int fd, std::string& body) const {
        std::string data;
        char buffer[4096];
        while (data.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ReadSome(fd, buffer, sizeof(buffer));
            if (n <= 0) return false;
            data.append(buffer, static_cast<std::size_t>(n));
        }
        const std::size_t body_start = data.find("\r\n\r\n") + 4;
        std::size_t content_length = 0;
        for (std::size_t i = 0; i < body_start;) {
            const std::size_t eol = data.find("\r\n", i);
            if (eol == std::string::npos || eol > body_start) break;
            const std::string line = data.substr(i, eol - i);
            const std::size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name = line.substr(0, colon);
                for (auto& c : name) c = static_cast<char>(::tolower(c));
                if (name == "content-length") content_length = std::stoul(line.substr(colon + 1));
            }
            i = eol + 2;
        }
        ReadFull(fd, data, body_start + content_length);
        if (data.size() < body_start + content_length) return false;
        body = data.substr(body_start, content_length);
        return true;
    }

    static void WriteAll(int fd, const std::string& text) {
        std::size_t sent = 0;
        while (sent < text.size()) {
#ifdef MSG_NOSIGNAL
            const ssize_t n = ::send(fd, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
#else
            const ssize_t n = ::write(fd, text.data() + sent, text.size() - sent);
#endif
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    std::string ResponseFor(const std::string& body) const {
        const nlohmann::json request = nlohmann::json::parse(body, nullptr, false);
        const std::string method = request.value("method", "");
        // The initialized notification carries no id and expects no body --
        // a bare 202 satisfies Notify().
        if (!request.contains("id")) {
            return "HTTP/1.1 202 Accepted\r\nContent-Length: 0\r\n\r\n";
        }
        nlohmann::json result = nlohmann::json::object();
        if (method == "initialize") {
            result = {{"protocolVersion", "2025-03-26"},
                      {"capabilities", nlohmann::json::object()},
                      {"serverInfo", {{"name", "raw"}, {"version", "0.0.1"}}}};
        } else if (method == "tools/list") {
            result = {{"tools", nlohmann::json::array({nlohmann::json{
                                    {"name", "echo"}, {"description", "Echo"},
                                    {"inputSchema", nlohmann::json{{"type", "object"}}}}})}};
        }
        nlohmann::json message = {{"jsonrpc", "2.0"}, {"id", request.at("id")},
                                  {"result", result}};
        const std::string payload = message.dump();
        return "HTTP/1.1 200 OK\r\n"
               "Content-Type: application/json\r\n"
               "mcp-session-id: raw-session-1\r\n"
               "Content-Length: " +
               std::to_string(payload.size()) + "\r\n\r\n" + payload;
    }

    void AcceptLoop() {
        for (;;) {
            if (!WaitReadable(listener_)) return;
            const int fd = ::accept(listener_, nullptr, nullptr);
            if (fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                    errno == ECONNABORTED) {
                    continue;
                }
                return;
            }
            // The accepted socket blocks again (it may inherit O_NONBLOCK):
            // its reads are bounded by WaitReadable, not by EAGAIN.
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
#ifdef SO_NOSIGPIPE
            int one = 1;  // a client gone mid-reply is EPIPE, not a dead test
            (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            ++connections_;
            // Serve several requests over this one connection: keep-alive.
            for (int served = 0; served < 8; ++served) {
                std::string body;
                if (!ReadRequest(fd, body)) break;
                WriteAll(fd, ResponseFor(body));
            }
            ::close(fd);
        }
    }

    int listener_ = -1;
    int port_ = 0;
    std::thread thread_;
    std::atomic<int> connections_{0};
    std::atomic<bool> stop_{false};
};

TEST_CASE("McpConnection http: one persistent connection rides the whole protocol", "[mcp_connection]") {
    // Open (initialize + notification) and tools/list are three separate
    // requests. The connection's HttpSession reuses its CURL handle, so they
    // must share ONE TCP connection -- the keep-alive win that per-call
    // handles (HttpClient) never had.
    CountingRawHttpServer server;
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    CHECK((*tools)[0].name == "echo");
    CHECK(server.connections() == 1);
}

TEST_CASE("McpConnection stdio: initialize, discovery, ping, tool call", "[mcp_connection]") {
    auto connection = OpenStdio("normal");

    McpConnection::Failure error;
    CHECK(connection->Ping(nullptr, error));

    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    REQUIRE(tools->size() == 4);
    CHECK((*tools)[0].name == "echo");
    CHECK((*tools)[0].input_schema.is_object());

    const McpCallOutcome outcome = connection->CallTool(
        "echo", nlohmann::json{{"text", "hello mcp"}}, nullptr);
    REQUIRE(outcome.ok);
    CHECK(outcome.result.at("content")[0].at("text") == "hello mcp");
    CHECK_FALSE(outcome.result.value("isError", true));
}

TEST_CASE("McpConnection stdio: teardown of an idle connection is fast, not the wedge grace",
          "[mcp_connection]") {
    // THE INVARIANT: Teardown's worker-join wait is a 250ms GRACE for a
    // worker that is genuinely wedged inside a blocking call -- it must not
    // be the common case's cost. An idle worker (parked in Loop()'s cv.wait
    // with nothing queued, the ordinary state between calls) should join in
    // microseconds. If Teardown notifies the worker's cv AFTER already
    // waiting on it (the bug this guards against), the wait always times
    // out, `joined` is always false, and every teardown -- including this
    // one -- pays the full 250ms and takes the detach branch instead of the
    // join branch.
    auto connection = OpenStdio("normal");
    McpConnection::Failure error;
    CHECK(connection->Ping(nullptr, error));  // worker parks between calls

    const auto started = std::chrono::steady_clock::now();
    connection.reset();  // ~McpConnection -> Teardown
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed < std::chrono::milliseconds(200));
}

TEST_CASE("McpConnection stdio: a tool error surfaces as an isError result", "[mcp_connection]") {
    auto connection = OpenStdio("normal");
    const McpCallOutcome outcome = connection->CallTool("fail", nlohmann::json::object(), nullptr);
    // A failing tool answers with a JSON-RPC *result* carrying isError -- a
    // protocol-valid response, not a transport failure. The adapter maps
    // that to is_error one layer up.
    REQUIRE(outcome.ok);
    CHECK(outcome.result.value("isError", true));
}

TEST_CASE("McpConnection stdio: slow tool honours the request timeout", "[mcp_connection]") {
    // 2 s request timeout against a tool that sleeps 10 s: the outcome must
    // arrive within the deadline harness bound, never hang.
    auto connection = OpenStdio("normal", {std::chrono::seconds(10), std::chrono::seconds(2)});
    const auto run = RunInBackground([&] {
        return connection->CallTool("slow", nlohmann::json{{"ms", 10000}}, nullptr);
    });
    CHECK(run.WaitFor(std::chrono::seconds(5)));
    if (run.Ready()) {
        const McpCallOutcome outcome = run.Get();
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error.find("timed out") != std::string::npos);
    }
}

TEST_CASE("McpConnection stdio: slow tool succeeds under a generous timeout", "[mcp_connection]") {
    auto connection = OpenStdio("normal", {std::chrono::seconds(10), std::chrono::seconds(10)});
    const McpCallOutcome outcome =
        connection->CallTool("slow", nlohmann::json{{"ms", 200}}, nullptr);
    CHECK(outcome.ok);
    CHECK(outcome.result.at("content")[0].at("text") == "done");
}

TEST_CASE("McpConnection stdio: cancellation returns promptly with an error", "[mcp_connection]") {
    auto connection = OpenStdio("normal", {std::chrono::seconds(10), std::chrono::seconds(10)});
    auto cancelled = std::make_shared<minimal::tools::CancelToken>();
    cancelled->Cancel();
    const auto run = RunInBackground([&] {
        return connection->CallTool("slow", nlohmann::json{{"ms", 10000}}, cancelled);
    });
    CHECK(run.WaitFor(std::chrono::seconds(2)));  // promptly: not after the 10 s tool
    if (run.Ready()) {
        const McpCallOutcome outcome = run.Get();
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error == "cancelled");
    }
}

TEST_CASE("McpConnection stdio: cancelling mid-call wakes the blocked waiter", "[mcp_connection]") {
    // The event-driven contract: a tool blocked on the token's cv wakes the
    // moment the token fires -- not on a poll slice, not after the deadline.
    auto connection = OpenStdio("hang", {std::chrono::seconds(10), std::chrono::seconds(30)});
    auto token = std::make_shared<minimal::tools::CancelToken>();
    const auto run = RunInBackground([&] {
        return connection->CallTool("hang", nlohmann::json::object(), token);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // let the call park
    token->Cancel();
    CHECK(run.WaitFor(std::chrono::seconds(2)));  // promptly: not after 30 s
    if (run.Ready()) {
        const McpCallOutcome outcome = run.Get();
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error == "cancelled");
    }
    // The wedged stdio child would outlive everything without teardown's
    // kill; the destructor handles it.
}

TEST_CASE("McpConnection stdio: hanging tool degrades to a bounded error", "[mcp_connection]") {
    auto connection = OpenStdio("hang", {std::chrono::seconds(10), std::chrono::milliseconds(400)});
    const auto run = RunInBackground(
        [&] { return connection->CallTool("hang", nlohmann::json::object(), nullptr); });
    CHECK(run.WaitFor(std::chrono::seconds(5)));
    if (run.Ready()) {
        const McpCallOutcome outcome = run.Get();
        CHECK_FALSE(outcome.ok);
        CHECK(outcome.error.find("timed out") != std::string::npos);
    }
}

TEST_CASE("McpConnection stdio: a server that stops reading cannot wedge a write",
          "[mcp_connection][regression]") {
    // The write to the server's stdin blocked with no deadline: once the pipe
    // was full, the worker never came back. The deaf server stops reading
    // once initialized; the call's arguments overflow the pipe. The request
    // timeout is roomy, so a loaded machine still sends the call.
    auto connection = OpenStdio("deaf", {std::chrono::seconds(10), std::chrono::seconds(2)});
    const auto run = RunInBackground([&] {
        (void)connection->CallTool("echo", {{"text", std::string(4 * 1024 * 1024, 'x')}},
                                   nullptr);
        // Answered by a worker that came back: the write gave up and closed
        // the connection. A wedged worker leaves this call to time out. The
        // failed ping says why (built with GCC, it used to say nothing).
        McpConnection::Failure error;
        (void)connection->Ping(nullptr, error);
        return error.message;
    });
    REQUIRE(run.WaitFor(std::chrono::seconds(30)));
    CHECK_THAT(run.Get(), Catch::Matchers::ContainsSubstring("stopped reading"));
}

TEST_CASE("McpConnection stdio: server dying mid-life degrades to a bounded error", "[mcp_connection]") {
    // 2 s: comfortably after the initialize handshake (~0.5-1 s), so Open sees a
    // LIVE server that then dies -- the state under test. 500 ms was flaky:
    // the child sometimes died mid-handshake.
    auto connection = OpenStdio("die_after_ms:2000", {std::chrono::seconds(10), std::chrono::seconds(10)});
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const auto run = RunInBackground([&] {
        McpConnection::Failure error;
        return connection->Ping(nullptr, error);
    });
    CHECK(run.WaitFor(std::chrono::seconds(5)));
    if (run.Ready()) {
        CHECK_FALSE(run.Get());  // dead server: false, not a hang
    }
}

TEST_CASE("McpConnection stdio: teardown kills a wedged call's child process", "[mcp_connection]") {
    // The hang tool parks the worker inside a call well past every deadline.
    // Teardown must kill the child anyway: the fake server writes its pid to
    // a file, and the test -- being the child's parent -- observes the death
    // via waitpid.
    char pid_file[] = "/tmp/minimal_fake_mcp_pid_XXXXXX";
    const int pid_fd = mkstemp(pid_file);
    REQUIRE(pid_fd != -1);
    close(pid_fd);  // only the name matters; the child writes the file

    McpEndpoint endpoint = StdioEndpoint("hang");
    endpoint.env["MINIMAL_FAKE_PID_FILE"] = pid_file;
    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(10), std::chrono::seconds(1)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);

    // Read the pid the child reported, then stop the caller's deadline from
    // mattering: the call itself times out at 1 s while the child hangs on.
    int child_pid = -1;
    for (int i = 0; i < 100 && child_pid <= 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::ifstream in(pid_file);
        int pid = -1;
        if (in >> pid) child_pid = pid;
    }
    REQUIRE(child_pid > 0);

    const auto run = RunInBackground([&] {
        return connection->CallTool("hang", nlohmann::json::object(), nullptr);
    });
    CHECK(run.WaitFor(std::chrono::seconds(5)));

    // Teardown (the destructor) while the worker is still wedged inside the
    // hung call: the child must die promptly.
    connection.reset();

    bool child_dead = false;
    for (int i = 0; i < 40; ++i) {  // 40 * 100 ms = 4 s bound
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        int status = 0;
        // The test process is the child's parent: 0 = still alive, pid =
        // dead (zombie or reaped by the shim's own destructor path), ECHILD
        // = already reaped by that path. All but 0 prove death.
        const pid_t result = waitpid(child_pid, &status, WNOHANG);
        if (result != 0) {
            child_dead = true;
            break;
        }
    }
    CHECK(child_dead);
    std::remove(pid_file);
}

namespace {

// Polls for `path` to exist, bounded.
bool AwaitFile(const std::string& path) {
    for (int i = 0; i < 100; ++i) {  // 100 * 50 ms = 5 s bound
        if (std::ifstream(path).good()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

}  // namespace

TEST_CASE("McpConnection stdio: the plugin's shutdown waits for a wedged teardown's threads",
          "[mcp_connection][shutdown]") {
    // A child that ignores SIGTERM keeps its call wedged past the join grace:
    // the teardown detaches the worker and an escalation that SIGKILLs the
    // child after kChildTerminateGrace. Both run this plugin's code and log,
    // so they are counted until they end: still running at a short bound,
    // ended within the shutdown's.
    char hang_file[] = "/tmp/minimal_fake_mcp_hang_XXXXXX";
    const int hang_fd = mkstemp(hang_file);
    REQUIRE(hang_fd != -1);
    close(hang_fd);
    std::remove(hang_file);  // the server creates it once the call is in flight

    McpEndpoint endpoint = StdioEndpoint("stubborn");
    endpoint.env["MINIMAL_FAKE_HANG_FILE"] = hang_file;
    McpConnection::Failure error;
    auto connection = McpConnection::Open(
        endpoint, {std::chrono::seconds(10), std::chrono::seconds(60)}, "test", "0.0.1", error);
    REQUIRE(connection != nullptr);

    // The caller lets go at its cancel; the worker stays in the call.
    auto cancel = std::make_shared<minimal::tools::CancelToken>();
    const auto run = RunInBackground([&] {
        return connection->CallTool("hang", nlohmann::json::object(), cancel);
    });
    REQUIRE(AwaitFile(hang_file));
    cancel->Cancel();
    REQUIRE(run.WaitFor(std::chrono::seconds(5)));

    connection.reset();
    CHECK_FALSE(McpConnection::WaitForThreads(std::chrono::milliseconds(0)));
    CHECK(McpConnection::WaitForThreads(minimal::mcp::kTeardownWindDownCeiling));
    std::remove(hang_file);
}

TEST_CASE("McpConnection http: teardown aborts a wedged call's transfer",
          "[mcp_connection][shutdown]") {
    // The server holds the call until the test ends; the request timeout is
    // far off. The teardown's abort ends the transfer, so the worker ends
    // within the shutdown's wait instead of at the request timeout.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false, .gate_call = true});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();
    McpConnection::Failure error;
    auto connection = McpConnection::Open(
        endpoint, {std::chrono::seconds(5), std::chrono::seconds(60)}, "test", "0.0.1", error);
    REQUIRE(connection != nullptr);

    auto cancel = std::make_shared<minimal::tools::CancelToken>();
    const auto run = RunInBackground([&] {
        return connection->CallTool("echo", nlohmann::json::object(), cancel);
    });
    bool in_flight = false;
    for (int i = 0; i < 100 && !in_flight; ++i) {  // 100 * 50 ms = 5 s bound
        in_flight = server.calls() > 0;
        if (!in_flight) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    REQUIRE(in_flight);
    cancel->Cancel();
    REQUIRE(run.WaitFor(std::chrono::seconds(5)));

    connection.reset();
    CHECK(McpConnection::WaitForThreads(minimal::mcp::kTeardownWindDownCeiling));
    server.ReleaseGate();
}

TEST_CASE("McpConnection stdio: garbage protocol output fails Open within the deadline", "[mcp_connection]") {
    // BackgroundResult needs a copyable T, so Open runs entirely on the
    // background thread and only its verdict crosses back.
    const auto run = RunInBackground([] {
        McpConnection::Failure error;
        auto connection = McpConnection::Open(StdioEndpoint("garbage"),
                                              {std::chrono::seconds(2), std::chrono::seconds(5)},
                                              "test", "0.0.1", error);
        return connection == nullptr;
    });
    CHECK(run.WaitFor(std::chrono::seconds(6)));
    if (run.Ready()) {
        CHECK(run.Get());  // bounded failure: Open returned null within the deadline
    }
}

TEST_CASE("McpConnection stdio: a server that never answers initialize says so", "[mcp_connection]") {
    // WaitSlot's generic "request timed out" used to win, leaving the
    // initialize-specific text dead.
    const auto run = RunInBackground([] {
        McpConnection::Failure error;
        auto connection = McpConnection::Open(StdioEndpoint("hang_init"),
                                              {std::chrono::milliseconds(500),
                                               std::chrono::seconds(5)},
                                              "test", "0.0.1", error);
        return connection == nullptr ? error.message : std::string("opened");
    });
    REQUIRE(run.WaitFor(std::chrono::seconds(10)));
    CHECK(run.Get() == "MCP initialize timed out");
}

TEST_CASE("McpConnection http: SSE-framed responses drive the full protocol", "[mcp_connection]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = true});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);

    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    REQUIRE(tools->size() == 1);
    CHECK((*tools)[0].name == "echo");

    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    REQUIRE(outcome.ok);
    CHECK(outcome.result.at("content")[0].at("text") == "http-echo");
}

TEST_CASE("McpConnection http: initialize keeps the server's capabilities and instructions",
          "[mcp_connection][regression]") {
    // The http handshake dropped its result: capabilities read "{}" and
    // instructions "" for every http server, and the client name sent was a
    // fixed one rather than the caller's.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test-client", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto capabilities = nlohmann::json::parse(connection->ServerCapabilitiesJson());
    CHECK(capabilities.contains("tools"));
    CHECK(connection->Instructions() == "Fake HTTP server.");
    CHECK(server.client_name() == "test-client");
}

TEST_CASE("McpConnection http: plain JSON responses work too", "[mcp_connection]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    REQUIRE(outcome.ok);
}

TEST_CASE("McpConnection http: a JSON-RPC error response is a failed call, not a throw", "[mcp_connection]") {
    FakeHttpMcpServer server;
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const McpCallOutcome outcome = connection->CallTool("boom", nlohmann::json::object(), nullptr);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.error.find("scripted rpc error") != std::string::npos);

    // Regression: the server's text was cut by raw bytes -- mid-character --
    // and its control characters reached the logs and the model as sent.
    const McpCallOutcome long_error =
        connection->CallTool("boom_long", nlohmann::json::object(), nullptr);
    CHECK_FALSE(long_error.ok);
    CHECK(long_error.error.find('\x1b') == std::string::npos);
    CHECK(long_error.error.find('\xc3') == std::string::npos);
    CHECK(long_error.error.find("y …[truncated]") != std::string::npos);
}

TEST_CASE("McpConnection http: tools/list pagination is followed", "[mcp_connection]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false, .list_pages = 3});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    REQUIRE(tools->size() == 3);
    CHECK((*tools)[0].name == "echo");
    CHECK((*tools)[2].name == "echo-2");
    CHECK(server.requests() == 5);  // initialize + initialized + 3 pages
}

TEST_CASE("McpConnection http: a server that never stops paginating hits the cap", "[mcp_connection]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false, .list_pages = 1000000});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5), 2},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    CHECK_FALSE(tools.has_value());
    CHECK(error.message.find("exceeded 2 pages") != std::string::npos);
    CHECK(error.message.find("max_list_pages") != std::string::npos);
    CHECK(server.requests() == 4);  // initialize + initialized + exactly 2 pages
}

TEST_CASE("McpConnection http: a stringified id echo still matches", "[mcp_connection]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = true, .id_as_string = true});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    // initialize itself rides the lenient match: the handshake must succeed.
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    REQUIRE(outcome.ok);
}

TEST_CASE(
    "McpConnection http: a server-initiated request sharing our id is not mistaken for our answer",
    "[mcp_connection][regression]") {
    // The bug: FrameIdMatches only compared the "id" field, never checking
    // the frame was actually a RESPONSE (has "result"/"error", not
    // "method"). Our own id counter and a compliant server's own outbound
    // request-id counter both commonly start at 1, so a server-initiated
    // request (e.g. sampling/createMessage) sharing our id was mistaken for
    // our response -- completing the call with an empty/garbage result
    // while the real response, sent right after, was ignored.
    FakeHttpMcpServer server(
        FakeHttpMcpServer::Options{.reply_sse = true, .colliding_request_frame = true});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    REQUIRE(tools.has_value());
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    REQUIRE(outcome.ok);
    REQUIRE(outcome.result.contains("content"));
    CHECK(outcome.result.at("content").at(0).at("text") == "http-echo");
}

TEST_CASE("McpConnection http: a stream with no matching frame is a named error", "[mcp_connection]") {
    FakeHttpMcpServer server(
        FakeHttpMcpServer::Options{.reply_sse = true, .no_response_frame = true});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(5)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto tools = connection->ListTools(nullptr, error);
    CHECK_FALSE(tools.has_value());
    CHECK(error.message.find("closed the stream without a response") != std::string::npos);
}

TEST_CASE("McpConnection http: a plain JSON body past the message cap is refused, not buffered",
          "[mcp_connection]") {
    // The streaming POST hands every chunk to the sink unbuffered, so the
    // transport's own body cap never applies: the sink is the bound.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{
        .reply_sse = false, .oversized_call_bytes = minimal::mcp::kMaxHttpResponseBytes + 1});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(10)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.error.find("exceeds") != std::string::npos);
}

TEST_CASE("McpConnection http: a silent server is bounded by the request timeout", "[mcp_connection]") {
    // The handler sleeps 2 s before answering; a 500 ms request timeout must
    // cap the transfer (the total cap applies in streaming mode too).
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = true, .call_delay_ms = 2000});
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();

    McpConnection::Failure error;
    // 1 s request timeout against a 2 s handler: the total cap applies in
    // streaming mode too, so the transfer aborts at the deadline.
    auto connection = McpConnection::Open(endpoint, {std::chrono::seconds(5), std::chrono::seconds(1)},
                                          "test", "0.0.1", error);
    REQUIRE(connection != nullptr);
    const auto run = RunInBackground([&] {
        return connection->CallTool("echo", nlohmann::json::object(), nullptr);
    });
    CHECK(run.WaitFor(std::chrono::seconds(3)));  // promptly: not after the 2 s handler
    if (run.Ready()) {
        const McpCallOutcome outcome = run.Get();
        CHECK_FALSE(outcome.ok);
        // Either the caller deadline ("request timed out") or the transport's
        // total cap ("MCP transport error: Timeout was reached") — both
        // bounded, both a timeout.
        CHECK((outcome.error.find("timed") != std::string::npos ||
               outcome.error.find("Timeout") != std::string::npos));
    }
}

namespace {

std::unique_ptr<McpConnection> OpenHttp(const FakeHttpMcpServer& server,
                                        McpLimits limits = {std::chrono::seconds(5),
                                                            std::chrono::seconds(5)}) {
    McpEndpoint endpoint;
    endpoint.transport = McpTransport::Http;
    endpoint.url = server.url();
    McpConnection::Failure error;
    auto connection = McpConnection::Open(endpoint, limits, "test", "0.0.1", error);
    if (!connection) FAIL(error.message);
    return connection;
}

}  // namespace

TEST_CASE("McpConnection http: a plain JSON answer to another id is not our response",
          "[mcp_connection][regression]") {
    // The SSE and stdio paths only accept a response frame carrying our id;
    // the plain-JSON path read any object as the answer, so a body for
    // another request completed the call as a success with an empty result.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false, .plain_wrong_id = true});
    auto connection = OpenHttp(server);
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.error.find("not its response") != std::string::npos);
}

TEST_CASE("McpConnection http: a call its caller abandoned while queued is never sent",
          "[mcp_connection][regression]") {
    // A cancelled caller returns at once, but its job stayed queued and ran
    // later: the server executed a tools/call the model was told had failed.
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{.reply_sse = false});
    auto connection = OpenHttp(server);
    auto cancelled = std::make_shared<minimal::tools::CancelToken>();
    cancelled->Cancel();
    const McpCallOutcome outcome =
        connection->CallTool("echo", nlohmann::json::object(), cancelled);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.caller_cancelled);
    // The worker is serial: once a later ping completes, the cancelled job
    // has been taken off the queue too.
    McpConnection::Failure error;
    REQUIRE(connection->Ping(nullptr, error));
    CHECK(server.calls() == 0);
}

TEST_CASE("McpConnection http: tools/list stops paging once its caller gave up",
          "[mcp_connection][regression]") {
    // Each page is its own request: without a check between pages, a
    // cancelled listing kept the worker paging to max_list_pages.
    FakeHttpMcpServer server(
        FakeHttpMcpServer::Options{.reply_sse = false, .list_pages = 1000000, .list_delay_ms = 20});
    auto connection = OpenHttp(server, {std::chrono::seconds(5), std::chrono::seconds(30)});
    auto token = std::make_shared<minimal::tools::CancelToken>();
    const auto run = RunInBackground([&] {
        McpConnection::Failure error;
        return connection->ListTools(token, error).has_value();
    });
    for (int i = 0; i < 1000 && server.list_pages_served() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(server.list_pages_served() >= 2);  // the listing is under way
    token->Cancel();
    REQUIRE(run.WaitFor(std::chrono::seconds(10)));
    CHECK_FALSE(run.Get());
    McpConnection::Failure error;
    REQUIRE(connection->Ping(nullptr, error));  // serial: the listing job has ended
    CHECK(server.list_pages_served() < static_cast<int>(minimal::mcp::kDefaultMaxListPages));
}

TEST_CASE("McpConnection http: a listing past its byte bound is refused",
          "[mcp_connection][regression]") {
    // Pages were bounded in count only: 100 pages of up to a message's bound
    // each, all held for the server's life.
    constexpr std::size_t kPage = minimal::mcp::kMaxToolListingBytes / 4;
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{
        .reply_sse = false, .list_pages = 1000000, .list_padding_bytes = kPage});
    auto connection = OpenHttp(server, {std::chrono::seconds(5), std::chrono::seconds(60)});
    McpConnection::Failure error;
    const auto tools = connection->ListTools(nullptr, error);
    CHECK_FALSE(tools.has_value());
    CHECK(error.message.find("bytes") != std::string::npos);
    CHECK(server.list_pages_served() <= 5);
}

TEST_CASE("McpConnection http: a response nested too deeply is refused before parsing",
          "[mcp_connection][regression]") {
    FakeHttpMcpServer server(FakeHttpMcpServer::Options{
        .reply_sse = false, .nested_call_depth = minimal::llm::kMaxJsonDepth * 4});
    auto connection = OpenHttp(server);
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    CHECK_FALSE(outcome.ok);
    CHECK(outcome.error.find("nested") != std::string::npos);
}

TEST_CASE("McpConnection http: the SSE media type matches in any case", "[mcp_connection]") {
    FakeHttpMcpServer server(
        FakeHttpMcpServer::Options{.reply_sse = true, .mixed_case_sse_type = true});
    auto connection = OpenHttp(server);
    const McpCallOutcome outcome = connection->CallTool("echo", nlohmann::json::object(), nullptr);
    REQUIRE(outcome.ok);
    CHECK(outcome.result.at("content")[0].at("text") == "http-echo");
}
