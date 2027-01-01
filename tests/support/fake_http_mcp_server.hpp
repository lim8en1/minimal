// One in-process streamable-http MCP server, scripted per test. Shared by the
// connection and manager tests. Deterministic: binds an ephemeral localhost
// port. httplib comes from vcpkg (cpp-httplib, the tests feature; wired for
// the whole test target in tests/CMakeLists.txt).
#pragma once

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

class FakeHttpMcpServer {
public:
    struct Options {
        bool reply_sse = true;
        int list_pages = 1;             // >1: tools/list answers with nextCursor pages
        bool id_as_string = false;      // echoes JSON-RPC ids as strings
        bool no_response_frame = false; // SSE reply carrying only unrelated frames
        int call_delay_ms = 0;          // tools/call sleeps before answering
        bool gate_initialize = false;   // initialize blocked until ReleaseGate()
        bool gate_call = false;         // tools/call blocked until ReleaseGate()
        // SSE reply is preceded by a server-initiated REQUEST frame (has
        // "method", no "result"/"error") sharing our own outbound id -- both
        // counters commonly start at 1. Models a real MCP server sending a
        // sampling/createMessage request on the same stream as our answer.
        bool colliding_request_frame = false;
        // >0: tools/call answers a plain application/json body this many
        // bytes long (not valid JSON -- only its size matters).
        std::size_t oversized_call_bytes = 0;
        // Non-empty: tools/list answers these names (one page) instead of "echo".
        std::vector<std::string> tool_names{};
        // Plain JSON tools/call answer carrying ANOTHER request's id.
        bool plain_wrong_id = false;
        int list_delay_ms = 0;               // each tools/list page sleeps first
        std::size_t list_padding_bytes = 0;  // each page's description is this long
        // >0: tools/call answers a plain JSON body of arrays nested this deep.
        std::size_t nested_call_depth = 0;
        // SSE replies say "Text/Event-Stream": media types are case-insensitive.
        bool mixed_case_sse_type = false;
    };

    FakeHttpMcpServer() : FakeHttpMcpServer(Options{}) {}
    explicit FakeHttpMcpServer(Options options) : options_(options) {
        server_.Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
            ++requests_;
            const nlohmann::json body = nlohmann::json::parse(req.body, nullptr, false);
            if (!body.is_object()) {
                res.status = 400;
                return;
            }
            const std::string method = body.value("method", "");

            if (method == "initialize") {
                AwaitGate(options_.gate_initialize);  // no-op unless gated
                session_id_ = "session-" + std::to_string(session_counter_++);
                res.set_header("mcp-session-id", session_id_);
                {
                    std::lock_guard<std::mutex> lock(info_mu_);
                    const auto& params = body.contains("params") ? body.at("params") : body;
                    client_name_ = params.contains("clientInfo") &&
                                           params.at("clientInfo").is_object()
                                       ? params.at("clientInfo").value("name", "")
                                       : "";
                }
                nlohmann::json result = {
                    {"protocolVersion", "2025-03-26"},
                    {"capabilities", {{"tools", nlohmann::json::object()}}},
                    {"instructions", "Fake HTTP server."},
                    {"serverInfo", {{"name", "fake-http"}, {"version", "0.0.1"}}}};
                Reply(res, body, result);
                return;
            }
            if (method == "notifications/initialized") {
                if (req.get_header_value("mcp-session-id") != session_id_) {
                    res.status = 400;  // session id not echoed
                    return;
                }
                res.status = 202;
                return;
            }
            // Everything after initialize requires the echoed session id.
            if (req.get_header_value("mcp-session-id") != session_id_) {
                res.status = 400;
                return;
            }
            if (method == "ping") {
                Reply(res, body, nlohmann::json::object());
                return;
            }
            if (method == "tools/list" && !options_.tool_names.empty()) {
                nlohmann::json tools = nlohmann::json::array();
                for (const auto& name : options_.tool_names) {
                    tools.push_back({{"name", name},
                                     {"description", "Listed"},
                                     {"inputSchema", nlohmann::json{{"type", "object"}}}});
                }
                Reply(res, body, nlohmann::json{{"tools", std::move(tools)}});
                return;
            }
            if (method == "tools/list") {
                if (options_.list_delay_ms > 0) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(options_.list_delay_ms));
                }
                const int page = static_cast<int>(list_pages_served_++);
                const bool more = page + 1 < options_.list_pages;
                const std::string tool_name =
                    page == 0 ? "echo" : "echo-" + std::to_string(page);
                nlohmann::json result = {
                    {"tools",
                     nlohmann::json::array({nlohmann::json{
                         {"name", tool_name},
                         {"description", options_.list_padding_bytes > 0
                                             ? std::string(options_.list_padding_bytes, 'd')
                                             : std::string("Echo")},
                         {"inputSchema", nlohmann::json{{"type", "object"}}}}})}};
                if (more) result["nextCursor"] = "page-" + std::to_string(page + 1);
                Reply(res, body, result);
                return;
            }
            if (method == "tools/call") {
                ++calls_;
                AwaitGate(options_.gate_call);  // no-op unless gated
                if (options_.call_delay_ms > 0) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(options_.call_delay_ms));
                }
                if (options_.oversized_call_bytes > 0) {
                    res.set_content(std::string(options_.oversized_call_bytes, 'x'),
                                    "application/json");
                    return;
                }
                if (options_.nested_call_depth > 0) {
                    res.set_content(std::string(options_.nested_call_depth, '[') +
                                        std::string(options_.nested_call_depth, ']'),
                                    "application/json");
                    return;
                }
                if (options_.plain_wrong_id) {
                    const nlohmann::json other = {
                        {"jsonrpc", "2.0"},
                        {"id", body.at("id").get<long long>() + 1000},
                        {"result", nlohmann::json::object()}};
                    res.set_content(other.dump(), "application/json");
                    return;
                }
                if (body.at("params").value("name", "") == "boom_long") {
                    // A terminal escape, then a two-byte character straddling
                    // the 2000-byte quote cap.
                    ReplyError(res, body,
                               nlohmann::json{{"code", -32000},
                                              {"message", "esc\x1b[31m" + std::string(1991, 'y') +
                                                              "\xc3\xa9" + std::string(100, 'z')}});
                    return;
                }
                if (body.at("params").value("name", "") == "boom") {
                    ReplyError(res, body, nlohmann::json{{"code", -32000},
                                                          {"message", "scripted rpc error"}});
                    return;
                }
                nlohmann::json result = {
                    {"content", nlohmann::json::array({nlohmann::json{
                                    {"type", "text"}, {"text", "http-echo"}}})},
                    {"isError", false}};
                Reply(res, body, result);
                return;
            }
            res.status = 404;
        });

        port_ = server_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        // listen_after_bind returns once accepting; give the socket a beat.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ~FakeHttpMcpServer() {
        ReleaseGate();
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/mcp"; }
    int requests() const { return requests_; }
    int calls() const { return calls_; }  // tools/call requests received
    int list_pages_served() const { return list_pages_served_; }
    // The clientInfo name the last initialize sent.
    std::string client_name() const {
        std::lock_guard<std::mutex> lock(info_mu_);
        return client_name_;
    }

    // Gate support: with gate_initialize, the initialize handler parks until
    // released -- a deterministic way to hold one server's connect while
    // proving another operation does not wait behind it. gate_call parks
    // tools/call the same way: a call wedged for as long as a test wants.
    void ReleaseGate() {
        {
            std::lock_guard<std::mutex> lock(gate_mu_);
            gate_open_ = true;
        }
        gate_cv_.notify_all();
    }

private:
    void AwaitGate(bool gated) {
        if (!gated) return;
        std::unique_lock<std::mutex> lock(gate_mu_);
        gate_cv_.wait(lock, [this] { return gate_open_; });
    }

    // SSE-framed reply (the shape the python SDK answers) or plain JSON.
    void Reply(httplib::Response& res, const nlohmann::json& body,
               const nlohmann::json& result) const {
        nlohmann::json message = {{"jsonrpc", "2.0"}, {"id", body.at("id")}, {"result", result}};
        if (options_.id_as_string) {
            message["id"] = std::to_string(body.at("id").get<long long>());
        }
        if (options_.no_response_frame && body.value("method", "") != "initialize") {
            // SSE frames that are protocol traffic but never OUR response:
            // a server notification, no id at all. Initialize still answers
            // normally -- the handshake cannot opt out, or Open would fail.
            res.set_content(
                "event: message\n"
                "data: {\"jsonrpc\":\"2.0\",\"method\":\"notifications/progress\"}\n\n",
                "text/event-stream");
            return;
        }
        if (options_.colliding_request_frame && options_.reply_sse &&
            body.value("method", "") != "initialize") {
            nlohmann::json request_frame = {{"jsonrpc", "2.0"},
                                            {"id", body.at("id")},
                                            {"method", "sampling/createMessage"},
                                            {"params", nlohmann::json::object()}};
            res.set_content("event: message\ndata: " + request_frame.dump() +
                            "\n\nevent: message\ndata: " + message.dump() + "\n\n",
                            "text/event-stream");
            return;
        }
        if (options_.reply_sse) {
            res.set_content("event: message\ndata: " + message.dump() + "\n\n",
                            options_.mixed_case_sse_type ? "Text/Event-Stream"
                                                         : "text/event-stream");
        } else {
            res.set_content(message.dump(), "application/json");
        }
    }

    void ReplyError(httplib::Response& res, const nlohmann::json& body,
                    const nlohmann::json& error) const {
        nlohmann::json message = {{"jsonrpc", "2.0"}, {"id", body.at("id")}, {"error", error}};
        if (options_.reply_sse) {
            res.set_content("event: message\ndata: " + message.dump() + "\n\n",
                            "text/event-stream");
        } else {
            res.set_content(message.dump(), "application/json");
        }
    }

    httplib::Server server_;
    std::thread thread_;
    int port_ = 0;
    int requests_ = 0;
    std::atomic<int> list_pages_served_{0};
    std::atomic<int> calls_{0};
    std::string session_id_;
    int session_counter_ = 0;
    Options options_;

    std::mutex gate_mu_;
    std::condition_variable gate_cv_;
    bool gate_open_ = false;

    mutable std::mutex info_mu_;
    std::string client_name_;  // guarded by info_mu_
};
