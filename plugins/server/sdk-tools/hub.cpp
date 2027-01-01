#include <algorithm>
#include <random>

#include <fmt/format.h>
#include <utility>

#include "minimal/common/utf8.hpp"
#include "minimal/plugins/plugin_refusal.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "sdk_tools.hpp"

namespace minimal::sdk_tools {

using nlohmann::json;
using plugins::PluginRefusal;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::string_view kRememberPrefix = "toolset:";

std::string NewToken() {
    std::random_device device;
    std::string out;
    for (std::size_t i = 0; i < kTokenWords; ++i) out += fmt::format("{:08x}", device());
    return out;
}

// A client-sent name as a refusal quotes it: cut to a tool name's length and
// folded, so a long or odd name does not come back whole.
std::string Quoted(std::string_view name) {
    constexpr std::string_view kCut = "…";
    std::string out = common::FoldControls(common::TruncateUtf8Bytes(name, kMaxToolNameBytes));
    // Cut once folded (a bad byte's U+FFFD is three), the marker inside the
    // bound.
    if (name.size() > kMaxToolNameBytes || out.size() > kMaxToolNameBytes) {
        out = common::TruncateUtf8Bytes(out, kMaxToolNameBytes - kCut.size());
        out += kCut;
    }
    return out;
}

tools::ToolResult Error(std::string text) {
    tools::ToolResult result;
    result.is_error = true;
    result.content_text = std::move(text);
    return result;
}

std::string RequireString(const json& request, const char* key) {
    if (!request.is_object() || !request.contains(key) || !request.at(key).is_string() ||
        request.at(key).get_ref<const std::string&>().empty()) {
        throw PluginRefusal(std::string("\"") + key + "\" must be a non-empty string");
    }
    return request.at(key).get<std::string>();
}

// What a serve request sent as its "protocol", for the refusal: a number as
// written, anything else only by its JSON type, so a client's string is
// never echoed back whole.
std::string SentProtocol(const json& request) {
    if (!request.is_object()) return "the request is not a JSON object";
    if (!request.contains("protocol")) return "missing";
    const auto& sent = request.at("protocol");
    if (sent.is_number()) return "got " + sent.dump();
    return std::string("got a JSON ") + sent.type_name();
}

// Whole seconds as "Ns"; anything else in milliseconds, so a sub-second
// timeout never reads "0s".
std::string Duration(std::chrono::milliseconds duration) {
    if (duration.count() % std::chrono::milliseconds(std::chrono::seconds(1)).count() == 0) {
        return std::to_string(std::chrono::duration_cast<std::chrono::seconds>(duration).count()) +
               "s";
    }
    return std::to_string(duration.count()) + "ms";
}

// A sink whose Closed() throws is treated as closed: one broken sink must
// not abort a pass over every connection.
bool SinkClosed(const plugins::PluginSubscriptionSink* sink) {
    if (sink == nullptr) return true;
    try {
        return sink->Closed();
    } catch (...) {
        return true;
    }
}

// One SDK tool: its spec is what the client declared; execute() hands the
// call to the hub, which routes it to a client and waits for the answer.
class SdkTool final : public tools::Tool {
public:
    SdkTool(std::weak_ptr<Hub> hub, std::string toolset, const ToolDecl& decl)
        : hub_(std::move(hub)), toolset_(std::move(toolset)), tool_(decl.name) {
        spec_.name = ToolName(toolset_, tool_);
        spec_.definition.name = spec_.name;
        spec_.definition.description = decl.description;
        spec_.definition.input_schema = decl.input_schema;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    tools::ToolResult execute(const json& input, tools::ToolContext& ctx) override {
        const auto hub = hub_.lock();
        if (!hub) return Error("sdk-tools is shut down");
        return hub->Invoke(toolset_, tool_, input, ctx);
    }

    std::string Summary(const json& input) const override {
        (void)input;
        return toolset_ + "." + tool_;
    }

private:
    std::weak_ptr<Hub> hub_;
    std::string toolset_;
    std::string tool_;
    tools::ToolSpec spec_;
};

}  // namespace

// --- toolset declarations ---------------------------------------------------------------

std::vector<ToolsetDecl> ParseToolsets(const json& request) {
    if (!request.is_object()) throw PluginRefusal("the serve request must be a JSON object");
    const json empty = json::array();
    const json& list = request.contains("toolsets") ? request.at("toolsets") : empty;
    if (!list.is_array()) throw PluginRefusal("\"toolsets\" must be an array");
    std::vector<ToolsetDecl> out;
    std::set<std::string> seen;
    for (const auto& entry : list) {
        ToolsetDecl decl;
        decl.name = RequireString(entry, "name");
        if (!IsValidName(decl.name)) {
            throw PluginRefusal("invalid toolset name '" + Quoted(decl.name) +
                                "': use [A-Za-z0-9_-], no \"__\", no trailing '_'");
        }
        // Checked for a toolset with no tools too: its tools' names are
        // checked one by one below, and it has none to check.
        if (!FitsAToolName(decl.name)) {
            throw PluginRefusal("toolset name '" + Quoted(decl.name) +
                                "' leaves no room for a tool name within " +
                                std::to_string(kMaxToolNameBytes) + " characters");
        }
        if (!seen.insert(decl.name).second) {
            throw PluginRefusal("toolset '" + decl.name + "' is declared twice");
        }
        if (!entry.contains("tools") || !entry.at("tools").is_array()) {
            throw PluginRefusal("toolset '" + decl.name + "': \"tools\" must be an array");
        }
        std::set<std::string> tool_names;
        json canonical = json::array();
        for (const auto& tool_entry : entry.at("tools")) {
            ToolDecl tool;
            tool.name = RequireString(tool_entry, "name");
            if (!IsValidName(tool.name)) {
                throw PluginRefusal("toolset '" + decl.name + "': invalid tool name '" +
                                    Quoted(tool.name) + "'");
            }
            if (ToolName(decl.name, tool.name).size() > kMaxToolNameBytes) {
                throw PluginRefusal("tool name '" + Quoted(ToolName(decl.name, tool.name)) +
                                    "' is over " + std::to_string(kMaxToolNameBytes) +
                                    " characters");
            }
            if (!tool_names.insert(tool.name).second) {
                throw PluginRefusal("toolset '" + decl.name + "': tool '" + tool.name +
                                    "' is declared twice");
            }
            if (tool_entry.contains("description")) {
                if (!tool_entry.at("description").is_string()) {
                    throw PluginRefusal("tool '" + tool.name + "': description must be a string");
                }
                tool.description = tool_entry.at("description").get<std::string>();
            }
            tool.input_schema = tool_entry.value("input_schema", json::object());
            if (!tool.input_schema.is_object()) {
                throw PluginRefusal("tool '" + tool.name + "': input_schema must be an object");
            }
            if (!tool.input_schema.contains("type")) tool.input_schema["type"] = "object";
            if (tool.input_schema.at("type") != "object") {
                throw PluginRefusal("tool '" + tool.name +
                                    "': input_schema must describe an object");
            }
            canonical.push_back({{"name", tool.name},
                                 {"description", tool.description},
                                 {"input_schema", tool.input_schema}});
            decl.tools.push_back(std::move(tool));
        }
        // Order-independent: objects are key-sorted by nlohmann, and the tools
        // are sorted by name, so the same tools declared in any order match.
        std::sort(canonical.begin(), canonical.end(),
                  [](const json& a, const json& b) { return a.at("name") < b.at("name"); });
        decl.fingerprint = canonical.dump();
        out.push_back(std::move(decl));
    }
    return out;
}

// --- hub lifecycle ------------------------------------------------------------------------

Hub::Hub(tools::ToolRegistry& registry, Settings settings, common::Logger& logger,
         plugins::PluginStorage* storage)
    : registry_(registry), settings_(settings), logger_(logger), storage_(storage) {
    if (!registry_.IsReserved(kPrefix)) registry_.ReserveNamespace(std::string(kPrefix));
    if (storage_ != nullptr) {
        try {
            for (const auto& key : storage_->Keys(kPluginName, kRememberPrefix)) {
                remembered_.insert(key.substr(kRememberPrefix.size()));
            }
            remembers_ = true;
        } catch (const std::exception& e) {
            logger_.warn("sdk-tools: could not read remembered toolsets: {}", e.what());
        }
    }
}

Hub::~Hub() { Shutdown(); }

void Hub::Start() {
    std::lock_guard<std::mutex> lock(watch_mu_);
    if (watcher_.joinable() || stopping_) return;
    watcher_ = std::thread([this] { WatchLoop(); });
}

void Hub::Shutdown() {
    // Held throughout: a second caller returns only once the first has
    // dropped every connection and failed every call.
    std::lock_guard<std::mutex> shutdown_lock(shutdown_mu_);
    std::thread watcher;
    {
        std::lock_guard<std::mutex> lock(watch_mu_);
        stopping_ = true;
        watcher = std::move(watcher_);  // whoever takes it joins it, exactly once
    }
    watch_cv_.notify_all();
    if (watcher.joinable()) {
        // Never taken: the watcher holds no reference to the hub and calls
        // nothing that reaches Shutdown, so the hub is never stopped (or
        // destroyed) from its own watcher. The guard only turns a self-join,
        // std::system_error, into a detach; every real Shutdown joins.
        if (watcher.get_id() == std::this_thread::get_id()) {
            watcher.detach();
        } else {
            watcher.join();
        }
    }
    std::vector<std::string> tokens;
    {
        // Set with the snapshot, under one lock: a Serve that registers
        // after it is refused, so nothing is left live past this.
        std::lock_guard<std::mutex> lock(mu_);
        shutting_down_ = true;
        for (const auto& [token, connection] : connections_) tokens.push_back(token);
    }
    for (const auto& token : tokens) Drop(token, "the server is shutting down");
    bound_cv_.notify_all();
}

void Hub::WatchLoop() {
    std::unique_lock<std::mutex> lock(watch_mu_);
    while (!stopping_) {
        watch_cv_.wait_for(lock, settings_.watch_interval, [this] { return stopping_; });
        if (stopping_) break;
        lock.unlock();
        try {
            WatchOnce();
        } catch (const std::exception& e) {  // a sink or the registry threw: keep watching
            logger_.warn("sdk-tools: watcher pass failed: {}", e.what());
        } catch (...) {
            logger_.warn("sdk-tools: watcher pass failed");
        }
        lock.lock();
    }
}

std::vector<std::string> Hub::ClosedConnections() const {
    std::vector<std::string> closed;
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [token, connection] : connections_) {
        if (SinkClosed(connection.sink.get())) closed.push_back(token);
    }
    return closed;
}

void Hub::WatchOnce() {
    const auto now = Clock::now();
    std::vector<std::string> closed;
    std::vector<std::pair<std::string, std::shared_ptr<plugins::PluginSubscriptionSink>>> beat;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& [token, connection] : connections_) {
            if (SinkClosed(connection.sink.get())) {
                closed.push_back(token);
            } else if (now - connection.last_push >= settings_.heartbeat_interval) {
                connection.last_push = now;
                beat.emplace_back(token, connection.sink);
            }
        }
    }
    const std::string heartbeat = json{{"type", "heartbeat"}}.dump();
    for (const auto& [token, sink] : beat) {
        bool pushed = false;
        try {
            pushed = sink->Push(heartbeat);
        } catch (...) {  // a sink that throws is as gone as one that refuses
        }
        if (!pushed) closed.push_back(token);
    }
    for (const auto& token : closed) Drop(token, "the SDK client disconnected");
}

// --- publication --------------------------------------------------------------------------

void Hub::Sync(const std::string& toolset) {
    // Serialized, and always publishes the CURRENT state: two racing syncs of
    // one toolset (a client leaving as another arrives) end with whichever
    // state is latest, never with a stale empty group over a live one.
    std::lock_guard<std::mutex> publish(publish_mu_);
    std::optional<ToolsetDecl> decl;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = served_.find(toolset);
        if (it != served_.end()) decl = it->second.decl;
    }
    std::vector<std::unique_ptr<tools::Tool>> tools;
    if (decl) {
        for (const auto& tool : decl->tools) {
            tools.push_back(std::make_unique<SdkTool>(weak_from_this(), toolset, tool));
        }
    }
    registry_.ReplaceGroupTools(Group(toolset), std::move(tools));
}

void Hub::Remember(const std::string& toolset) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!remembered_.insert(toolset).second) return;
    }
    if (storage_ == nullptr) return;
    try {
        storage_->Set(kPluginName, std::string(kRememberPrefix) + toolset, "1");
    } catch (const std::exception& e) {
        logger_.warn("sdk-tools: could not remember toolset '{}': {}", toolset, e.what());
    }
}

std::vector<std::string> Hub::KnownToolsets() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::set<std::string> all(remembered_.begin(), remembered_.end());
    for (const auto& [name, served] : served_) all.insert(name);
    return {all.begin(), all.end()};
}

std::optional<std::vector<std::string>> Hub::LintableToolsets() const {
    if (!remembers_) return std::nullopt;
    return KnownToolsets();
}

bool Hub::IsServed(const std::string& toolset) const {
    std::lock_guard<std::mutex> lock(mu_);
    return served_.count(toolset) != 0;
}

// --- endpoint operations ------------------------------------------------------------------

std::string Hub::Serve(const json& request, std::shared_ptr<plugins::PluginSubscriptionSink> sink) {
    if (!sink) throw PluginRefusal("serve needs a subscription");
    if (!request.is_object() || !request.contains("protocol") ||
        !request.at("protocol").is_number_integer() ||
        request.at("protocol").get<std::int64_t>() != kProtocolVersion) {
        throw PluginRefusal("unsupported sdk-tools protocol: \"protocol\" must be " +
                            std::to_string(kProtocolVersion) +
                            ", the version this server speaks (" + SentProtocol(request) + ")");
    }
    auto decls = ParseToolsets(request);
    // A client restarting with changed tools would otherwise be refused until
    // the watcher noticed its previous connection is gone. Only the cheap
    // Closed() check: no pushes to other clients on this client's thread.
    for (const auto& gone : ClosedConnections()) Drop(gone, "the SDK client disconnected");

    const std::string token = NewToken();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_) throw PluginRefusal("the server is shutting down");
        for (const auto& decl : decls) {
            const auto it = served_.find(decl.name);
            if (it != served_.end() && it->second.decl.fingerprint != decl.fingerprint) {
                throw PluginRefusal("toolset '" + decl.name +
                                    "' is already served, with different tools, by another "
                                    "SDK client");
            }
        }
        // Registered (so a bind with the token works) but serving nothing yet:
        // no call can be routed here before the client has its token.
        Connection connection;
        connection.token = token;
        connection.sink = sink;
        connection.last_push = Clock::now();
        connections_.emplace(token, std::move(connection));
    }
    const json ready{{"type", "ready"}, {"token", token}, {"protocol", kProtocolVersion}};
    bool pushed = false;
    try {
        pushed = sink->Push(ready.dump());
    } catch (...) {
        // Registered above: unregister before the fault leaves, or the
        // connection stayed with no client behind it.
        Drop(token, "could not send ready to the SDK client");
        throw;
    }
    if (!pushed) {
        // The sink may be closed because a Shutdown already ended it: that
        // is the shutdown's refusal, not a client that left.
        Drop(token, "the SDK client disconnected");
        if (ShuttingDown()) throw PluginRefusal("the server is shutting down");
        return token;
    }

    std::vector<std::string> first_served;
    std::string lost_race;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto self = connections_.find(token);
        if (self == connections_.end()) {
            // Dropped meanwhile: by a Shutdown, a refusal like the one at
            // registration; else the client left, and its stream is ending.
            if (shutting_down_) throw PluginRefusal("the server is shutting down");
            return token;
        }
        // Re-checked: another client may have served a name, with different
        // tools, between the check above and here. Refused as the check
        // above refuses -- whole: serving the rest would leave this client
        // live while the toolset it declared is someone else's.
        for (const auto& decl : decls) {
            const auto it = served_.find(decl.name);
            if (it != served_.end() && !it->second.tokens.empty() &&
                it->second.decl.fingerprint != decl.fingerprint) {
                lost_race = decl.name;
                break;
            }
        }
        for (auto& decl : decls) {
            if (!lost_race.empty()) break;
            auto& served = served_[decl.name];
            self->second.toolsets.push_back(decl.name);
            if (served.tokens.empty()) {
                first_served.push_back(decl.name);
                served.decl = std::move(decl);
            }
            served.tokens.push_back(token);
        }
    }
    if (!lost_race.empty()) {
        // Refused as the first check refuses: the ready frame is only queued,
        // and a refusal ends the stream with the reason instead of a clean
        // end the client would read as the server letting it go.
        const std::string why = "toolset '" + lost_race +
                                "' is already served, with different tools, by another SDK client";
        Drop(token, why);
        throw PluginRefusal(why);
    }
    for (const auto& name : first_served) Sync(name);
    bound_cv_.notify_all();
    // A Shutdown that began after the block above dropped this connection
    // too: refused, as a Serve it caught earlier is, and nothing remembered
    // for a toolset it never served.
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shutting_down_ && connections_.count(token) == 0) {
            throw PluginRefusal("the server is shutting down");
        }
    }
    for (const auto& name : first_served) Remember(name);
    return token;
}

bool Hub::ShuttingDown() const {
    std::lock_guard<std::mutex> lock(mu_);
    return shutting_down_;
}

Hub::Connection& Hub::ConnectionFor(const json& request) {
    const std::string token = RequireString(request, "token");
    const auto it = connections_.find(token);
    if (it == connections_.end()) {
        throw PluginRefusal("unknown token: the subscription it belonged to has ended");
    }
    return it->second;
}

void Hub::Result(const json& request) {
    const std::string call_id = RequireString(request, "call_id");
    tools::CancelTokenPtr wake;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const std::string token = RequireString(request, "token");
        const auto it = calls_.find(call_id);
        if (it == calls_.end()) {
            throw PluginRefusal("no pending call '" + call_id +
                                "' (it finished, timed out or was cancelled)");
        }
        auto& pending = *it->second;
        if (pending.token != token) throw PluginRefusal("call '" + call_id + "' is not yours");
        if (pending.done) throw PluginRefusal("call '" + call_id + "' was already answered");
        // Validated before anything is written: a refused answer leaves the
        // pending call as it was.
        if (request.contains("is_error") && !request.at("is_error").is_boolean()) {
            throw PluginRefusal("\"is_error\" must be a boolean");
        }
        const json& content = request.contains("content") ? request.at("content") : json("");
        pending.result.content_text =
            content.is_string() ? content.get<std::string>() : content.dump();
        pending.result.is_error = request.contains("is_error") && request.at("is_error").get<bool>();
        if (request.contains("display") && request.at("display").is_object()) {
            pending.result.display = request.at("display");
        }
        pending.done = true;
        wake = pending.wake;
    }
    if (wake) wake->Notify();
}

void Hub::Bind(const json& request) {
    const std::string session_id = RequireString(request, "session_id");
    {
        std::lock_guard<std::mutex> lock(mu_);
        bindings_[session_id] = ConnectionFor(request).token;
    }
    bound_cv_.notify_all();
}

void Hub::Unbind(const json& request) {
    const std::string session_id = RequireString(request, "session_id");
    std::lock_guard<std::mutex> lock(mu_);
    const std::string& token = ConnectionFor(request).token;
    const auto it = bindings_.find(session_id);
    if (it != bindings_.end() && it->second == token) bindings_.erase(it);
}

json Hub::Status() const {
    std::lock_guard<std::mutex> lock(mu_);
    json connections = json::array();
    for (const auto& [token, connection] : connections_) {
        std::size_t bound = 0;
        for (const auto& [session, owner] : bindings_) bound += owner == token ? 1 : 0;
        connections.push_back({{"toolsets", connection.toolsets},
                               {"pending_calls", connection.calls.size()},
                               {"bound_sessions", bound}});
    }
    json toolsets = json::object();
    for (const auto& [name, served] : served_) {
        json tool_names = json::array();
        for (const auto& tool : served.decl.tools) tool_names.push_back(ToolName(name, tool.name));
        toolsets[name] = {{"servers", served.tokens.size()}, {"tools", tool_names}};
    }
    return {{"protocol", kProtocolVersion},
            {"connections", connections},
            {"toolsets", toolsets},
            {"remembered", std::vector<std::string>(remembered_.begin(), remembered_.end())}};
}

// --- sessions -----------------------------------------------------------------------------

void Hub::NoteSession(const std::string& session_id, const std::string& parent_session_id) {
    if (parent_session_id.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mu_);
        parents_[session_id] = parent_session_id;
    }
    bound_cv_.notify_all();
}

void Hub::ForgetSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    bindings_.erase(session_id);
    parents_.erase(session_id);
}

// --- calls --------------------------------------------------------------------------------

std::optional<std::string> Hub::RouteLocked(const std::string& toolset,
                                            const std::string& session_id) const {
    const auto served = served_.find(toolset);
    if (served == served_.end()) return std::nullopt;
    const auto& tokens = served->second.tokens;
    const auto serves = [&tokens](const std::string& token) {
        return std::find(tokens.begin(), tokens.end(), token) != tokens.end();
    };
    std::string current = session_id;
    for (std::size_t depth = 0; depth < kMaxParentDepth && !current.empty(); ++depth) {
        const auto bound = bindings_.find(current);
        if (bound != bindings_.end() && serves(bound->second)) return bound->second;
        const auto parent = parents_.find(current);
        if (parent == parents_.end()) break;
        current = parent->second;
    }
    if (tokens.size() == 1) return tokens.front();
    return std::nullopt;
}

tools::ToolResult Hub::Invoke(const std::string& toolset, const std::string& tool,
                              const json& input, tools::ToolContext& ctx) {
    const auto start = Clock::now();
    auto wake = ctx.cancel_token ? ctx.cancel_token : std::make_shared<tools::CancelToken>();
    const auto cancelled = [&] {
        return wake->IsCancelled() || (ctx.is_cancelled && ctx.is_cancelled());
    };

    auto pending = std::make_shared<PendingCall>();
    pending->wake = wake;
    std::string call_id;
    std::shared_ptr<plugins::PluginSubscriptionSink> sink;
    const auto bind_deadline = start + settings_.bind_wait;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            if (served_.count(toolset) == 0) {
                return Error("no SDK client is serving toolset '" + toolset + "'");
            }
            if (const auto route = RouteLocked(toolset, ctx.session_id)) {
                auto& connection = connections_.at(*route);
                call_id = "c" + std::to_string(++next_call_);
                pending->token = *route;
                calls_[call_id] = pending;
                connection.calls.insert(call_id);
                connection.last_push = Clock::now();
                sink = connection.sink;
                break;
            }
            // Several clients serve it and none bound this session (or an
            // ancestor): wait a little for the bind to land.
            const auto now = Clock::now();
            if (now >= bind_deadline) {
                return Error("toolset '" + toolset +
                             "' is served by several SDK clients, and none of them bound "
                             "session " + ctx.session_id);
            }
            bound_cv_.wait_until(lock, std::min(bind_deadline, now + kWaitSlice));
        }
        if (cancelled()) return Error("the call was cancelled");  // never under mu_
    }

    // Every exit before the wait below unregisters the call: a registered
    // call nobody waits on stayed in calls_ for good.
    const auto unregister = [&] {
        std::lock_guard<std::mutex> lock(mu_);
        calls_.erase(call_id);
        if (const auto it = connections_.find(pending->token); it != connections_.end()) {
            it->second.calls.erase(call_id);
        }
    };
    // Routed but not yet sent: a turn cancelled meanwhile sends nothing.
    if (cancelled()) {
        unregister();
        return Error("the call was cancelled");
    }
    const json call{{"type", "call"},        {"call_id", call_id},
                    {"session_id", ctx.session_id}, {"tool_use_id", ctx.tool_use_id},
                    {"toolset", toolset},    {"tool", tool},
                    {"input", input}};
    bool pushed = false;
    try {
        // Replacing: the input is the model's, and ill-formed UTF-8 in it
        // made the strict dump throw out of Invoke.
        pushed = sink->Push(call.dump(-1, ' ', false, json::error_handler_t::replace));
    } catch (const std::exception& error) {
        unregister();
        return Error(std::string("could not send the call to the SDK client: ") + error.what());
    } catch (...) {
        unregister();
        return Error("could not send the call to the SDK client");
    }
    if (!pushed) {
        Drop(pending->token, "the SDK client disconnected");
        unregister();
        return Error("the SDK client serving toolset '" + toolset + "' disconnected");
    }

    // The client's whole budget, from the moment it has the call.
    const auto deadline = Clock::now() + settings_.call_timeout;
    bool was_cancelled = false;
    bool timed_out = false;
    {
        // Lock order: the token's mutex, then mu_ (Result/Drop take mu_ and
        // release it BEFORE notifying the token, so no inversion).
        std::unique_lock<std::mutex> token_lock(wake->Mu());
        while (true) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (pending->done) break;
            }
            if (cancelled()) {
                was_cancelled = true;
                break;
            }
            const auto now = Clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            wake->Cv().wait_until(token_lock, std::min(deadline, now + kWaitSlice));
        }
    }

    std::shared_ptr<plugins::PluginSubscriptionSink> cancel_to;
    {
        std::lock_guard<std::mutex> lock(mu_);
        calls_.erase(call_id);
        const auto it = connections_.find(pending->token);
        if (it != connections_.end()) {
            it->second.calls.erase(call_id);
            if (!pending->done) cancel_to = it->second.sink;
        }
        if (pending->done) return pending->result;
    }
    if (cancel_to) {
        // Best effort, and guarded like every sink call: the answer below
        // stands whatever the push does; a dead client is the watcher's.
        try {
            cancel_to->Push(json{{"type", "cancel"}, {"call_id", call_id}}.dump());
        } catch (...) {
        }
    }
    if (was_cancelled) return Error("the call was cancelled");
    (void)timed_out;
    return Error("the SDK client did not answer within " + Duration(settings_.call_timeout));
}

void Hub::Drop(const std::string& token, const std::string& why) {
    std::vector<tools::CancelTokenPtr> wake;
    std::vector<std::string> orphaned;
    std::shared_ptr<plugins::PluginSubscriptionSink> sink;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = connections_.find(token);
        if (it == connections_.end()) return;
        sink = it->second.sink;
        for (const auto& call_id : it->second.calls) {
            const auto call = calls_.find(call_id);
            if (call == calls_.end() || call->second->done) continue;
            call->second->done = true;
            call->second->result = Error(why);
            if (call->second->wake) wake.push_back(call->second->wake);
        }
        for (auto binding = bindings_.begin(); binding != bindings_.end();) {
            binding = binding->second == token ? bindings_.erase(binding) : std::next(binding);
        }
        for (const auto& name : it->second.toolsets) {
            const auto served = served_.find(name);
            if (served == served_.end()) continue;
            auto& tokens = served->second.tokens;
            tokens.erase(std::remove(tokens.begin(), tokens.end(), token), tokens.end());
            if (tokens.empty()) {
                served_.erase(served);
                orphaned.push_back(name);
            }
        }
        connections_.erase(it);
    }
    for (const auto& token_ptr : wake) token_ptr->Notify();
    bound_cv_.notify_all();  // calls waiting to route re-check (fail fast if now unserved)
    for (const auto& name : orphaned) Sync(name);
    // Guarded: a throwing End must not abort Shutdown's loop over every
    // client, nor skip Invoke's unregister after a failed push.
    if (sink) {
        try {
            sink->End();
        } catch (const std::exception& e) {
            logger_.warn("sdk-tools: ending a client's subscription failed: {}", e.what());
        } catch (...) {
            logger_.warn("sdk-tools: ending a client's subscription failed");
        }
    }
    logger_.info("sdk-tools: client dropped ({})", why);
}

}  // namespace minimal::sdk_tools
