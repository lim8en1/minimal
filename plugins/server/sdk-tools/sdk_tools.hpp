#pragma once

// sdk-tools: tools whose implementation lives in a connected SDK client.
//
// A client opens a subscription (`PluginSubscribe sdk-tools serve`) declaring
// toolsets; each toolset is published as the tool group "sdk__<toolset>__"
// and is a member of the tool source "sdk", so a preset opts in with
// `plugins: {sdk-tools: {options: {toolsets: [<toolset>]}}}`. A call to one of those tools is pushed
// down the subscription, and the tool blocks until the client answers with
// `PluginCall sdk-tools result`. See README.md for the wire protocol.
//
// Tool groups are global in core (ToolSource::Activate has no session), so
// the hub routes each call by the calling session: the client that BOUND the
// session (or an ancestor of it) when it serves the toolset, else the
// toolset's only server.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/session_observer.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/tools/cancel_token.hpp"
#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/tool.hpp"
#include "minimal/tools/tool_registry.hpp"
#include "minimal/tools/tool_source.hpp"

#include "permission.hpp"
#include "policy.hpp"

namespace minimal::plugins {
class PluginStorage;
}

namespace minimal::sdk_tools {

inline constexpr std::string_view kPluginName = "sdk-tools";
inline constexpr std::string_view kToolSourceName = "sdk";
inline constexpr std::string_view kPrefix = "sdk__";
inline constexpr std::string_view kSeparator = "__";
// The wire protocol's version (README "Protocol (version 1)"): a fact both
// ends agree on, bumped only with an incompatible protocol change.
inline constexpr int kProtocolVersion = 1;  // NOLINT(readability-magic-numbers): protocol version

// --- naming ----------------------------------------------------------------------------

// A toolset or tool name: [A-Za-z0-9_-], non-empty, no "__" (the separator)
// and no trailing '_' (so "a_"+"_x" and "a"+"__x" cannot collide).
bool IsValidName(std::string_view name);
std::string ToolName(std::string_view toolset, std::string_view tool);
std::string Group(std::string_view toolset);
// Whether a toolset named so leaves room in kMaxToolNameBytes for a tool:
// Serve refuses one that does not, so no preset can name it either.
bool FitsAToolName(std::string_view toolset);
// The toolset of an "sdk__<toolset>__<tool>" name, or "" when it is not one.
std::string ToolsetOf(std::string_view tool_name);

// --- settings --------------------------------------------------------------------------

struct Settings {
    std::chrono::milliseconds call_timeout = kDefaultCallTimeout;
    std::chrono::milliseconds bind_wait = kDefaultBindWait;
    std::chrono::milliseconds watch_interval = kWatchInterval;
    std::chrono::milliseconds heartbeat_interval = kHeartbeatInterval;
};

// plugins.d/sdk-tools.json (its "permissions" member is lifted out by core
// before this sees the file). Throws on an invalid value.
Settings ParseSettings(const nlohmann::json& config);

// --- the hub ---------------------------------------------------------------------------

struct ToolDecl {
    std::string name;
    std::string description;
    nlohmann::json input_schema;
};

struct ToolsetDecl {
    std::string name;
    std::vector<ToolDecl> tools;
    std::string fingerprint;  // canonical JSON of the tools: equal declarations share
};

// Parses and validates a `serve` request's "toolsets". Throws PluginRefusal.
std::vector<ToolsetDecl> ParseToolsets(const nlohmann::json& request);

class Hub : public std::enable_shared_from_this<Hub> {
public:
    // `storage` (may be null) remembers every toolset ever served, so a
    // preset naming one is not flagged at the next startup.
    Hub(tools::ToolRegistry& registry, Settings settings, common::Logger& logger,
        plugins::PluginStorage* storage = nullptr);
    ~Hub();
    Hub(const Hub&) = delete;
    Hub& operator=(const Hub&) = delete;

    // Starts the watcher thread (disconnect detection + heartbeats).
    void Start();
    // Stops the watcher and fails every pending call; a Serve after it is
    // refused. Idempotent.
    void Shutdown();

    // --- endpoint operations (throw PluginRefusal on a bad request) ---
    // Registers a client, pushes {"type":"ready"} with its token, then
    // publishes its toolsets (so no call reaches it before the token).
    std::string Serve(const nlohmann::json& request,
                      std::shared_ptr<plugins::PluginSubscriptionSink> sink);
    void Result(const nlohmann::json& request);
    void Bind(const nlohmann::json& request);
    void Unbind(const nlohmann::json& request);
    nlohmann::json Status() const;

    // --- tool source ---
    std::vector<std::string> KnownToolsets() const;
    // KnownToolsets() when it covers every toolset ever served here -- the
    // remembered ones were read from storage -- else nullopt: a name missing
    // from it is then no evidence of a typo.
    std::optional<std::vector<std::string>> LintableToolsets() const;
    bool IsServed(const std::string& toolset) const;

    // --- session observer ---
    void NoteSession(const std::string& session_id, const std::string& parent_session_id);
    void ForgetSession(const std::string& session_id);

    // --- the tools ---
    tools::ToolResult Invoke(const std::string& toolset, const std::string& tool,
                             const nlohmann::json& input, tools::ToolContext& ctx);

    // Runs one watcher pass now (tests drive this instead of the thread).
    void WatchOnce();

private:
    struct PendingCall {
        std::string token;
        bool done = false;
        tools::ToolResult result;
        tools::CancelTokenPtr wake;
    };
    struct Connection {
        std::string token;
        std::shared_ptr<plugins::PluginSubscriptionSink> sink;
        std::vector<std::string> toolsets;
        std::set<std::string> calls;
        std::chrono::steady_clock::time_point last_push;
    };
    struct Served {
        ToolsetDecl decl;                 // what the first server declared
        std::vector<std::string> tokens;  // its servers, in connect order
    };

    // Under mu_.
    std::optional<std::string> RouteLocked(const std::string& toolset,
                                           const std::string& session_id) const;
    Connection& ConnectionFor(const nlohmann::json& request);

    // Tokens whose sink reports closed (a cheap check, no pushes).
    std::vector<std::string> ClosedConnections() const;
    // Republish one toolset's group to match served_ (empty when unserved).
    void Sync(const std::string& toolset);
    void Remember(const std::string& toolset);
    // Removes a client: fails its pending calls, drops its bindings, and
    // unpublishes the toolsets it was the last server of.
    void Drop(const std::string& token, const std::string& why);
    void WatchLoop();
    bool ShuttingDown() const;  // takes mu_

    tools::ToolRegistry& registry_;
    Settings settings_;
    common::Logger& logger_;
    plugins::PluginStorage* storage_;

    std::mutex publish_mu_;  // serializes Sync
    mutable std::mutex mu_;
    std::condition_variable bound_cv_;  // a Bind or Serve landed
    std::map<std::string, Connection> connections_;
    std::map<std::string, Served> served_;
    std::map<std::string, std::string> bindings_;  // session -> token
    std::map<std::string, std::string> parents_;   // session -> parent session
    std::map<std::string, std::shared_ptr<PendingCall>> calls_;
    std::set<std::string> remembered_;
    bool remembers_ = false;       // remembered_ was read from storage (set once, in the ctor)
    bool shutting_down_ = false;   // Shutdown has begun: Serve refuses
    std::uint64_t next_call_ = 0;

    std::mutex shutdown_mu_;  // serializes Shutdown; taken before every other lock
    std::mutex watch_mu_;
    std::condition_variable watch_cv_;
    bool stopping_ = false;
    std::thread watcher_;
};

// --- core-facing adapters -------------------------------------------------------------

class SdkToolSource final : public tools::ToolSource {
public:
    explicit SdkToolSource(std::shared_ptr<Hub> hub) : hub_(std::move(hub)) {}
    std::vector<std::string> Members() const override;
    // A preset's options for this plugin: `toolsets: [<toolset>, ...]`. No
    // `toolsets`: none.
    std::vector<std::string> MembersFor(const nlohmann::json& options) const override;
    std::string GroupOf(const std::string& member) const override;
    bool Activate(const std::string& member, std::string& error) override;
    std::string ReconnectHint(const std::string& member) const override;

private:
    std::shared_ptr<Hub> hub_;
};

class SdkEndpoint final : public plugins::PluginEndpoint {
public:
    explicit SdkEndpoint(std::shared_ptr<Hub> hub) : hub_(std::move(hub)) {}
    std::string Call(const std::string& method, const std::string& json_payload) override;
    bool Subscribe(const std::string& method, const std::string& json_payload,
                   std::shared_ptr<plugins::PluginSubscriptionSink> sink) override;

private:
    std::shared_ptr<Hub> hub_;
};

class SdkSessionObserver final : public agent::SessionObserver {
public:
    explicit SdkSessionObserver(std::weak_ptr<Hub> hub) : hub_(std::move(hub)) {}
    void OnSessionCreated(const agent::SessionInfo& info) override;
    void OnSessionEnded(const agent::SessionInfo& info) override;

private:
    std::weak_ptr<Hub> hub_;
};

// `known_toolsets` answers Hub::LintableToolsets for the startup lint of
// rules naming a toolset never served. With no function, or one answering
// nullopt, nothing is linted; an empty list means none was ever served.
using KnownToolsetsFn = std::function<std::optional<std::vector<std::string>>()>;
std::shared_ptr<const tools::PermissionModel> MakePermissionModel(
    KnownToolsetsFn known_toolsets = {});

}  // namespace minimal::sdk_tools
