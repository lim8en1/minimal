#include "minimal/mcp/mcp_connection.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "minimal/common/in_flight.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/sidecar/process.hpp"
#include "minimal/net/http_client.hpp"
#include "minimal/net/sse_parser.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/common/http_status.hpp"
#include "policy.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/sidecar/policy.hpp"

namespace minimal::mcp {

namespace {

constexpr const char* kProtocolVersion = "2025-03-26";

// Completion slot for one call. Shared between caller and worker: the caller
// may give up on deadline or cancellation while the job still runs, so the
// slot must outlive the caller's interest. Waiters do NOT wait on the slot --
// they wait on the call's cancellation token (see WaitSlot), whose cv the
// completion path notifies too.
template <typename T>
struct Slot {
    std::mutex mu;  // guards value/error/skipped_for_cancel
    std::optional<T> value;
    std::string error;
    // The worker skipped the job because its caller's token had fired: the
    // caller's cancel, whatever the token says by the time the caller reads.
    bool skipped_for_cancel = false;
    std::atomic<bool> done{false};  // set LAST, release: publish after value/error

    void Complete(std::optional<T> v, std::string e) {
        {
            std::lock_guard<std::mutex> lock(mu);
            value = std::move(v);
            error = std::move(e);
        }
        done.store(true, std::memory_order_release);
    }
};

// A null token means "no cancellation path": the wait still needs a cv to be
// woken by the completion notify, so it shares this process-wide dummy. It is
// never cancelled, and a stray wake from another null-token completion is
// harmless -- waiters re-check their own slot.
tools::CancelToken& TokenFor(const tools::CancelTokenPtr& cancel) {
    static tools::CancelToken never_cancelled;
    return cancel != nullptr ? *cancel : never_cancelled;
}

// How a wait ended. Typed rather than a sentinel string in `error`: the
// caller-cancelled case changes what the manager does to the connection
// (leave it alive -- the server did nothing wrong), and detecting that by
// comparing the human-facing message against the literal "cancelled" broke
// silently under any rename.
enum class WaitResult { kCompleted, kCallerCancelled, kTimedOut, kSlotError };

// Waits until the slot completes, the token is cancelled, or the deadline
// passes. Zero polling: the completion path notifies the token's cv, so the
// waiter wakes on exactly the events that can change its outcome. kCompleted
// when the slot completed; otherwise `error` is set -- the underlying job
// keeps running in the background either way.
//
// Lock order: the token mutex is held across the predicate loop and the wait,
// then RELEASED before slot.mu is taken -- the worker's completion path takes
// them in the opposite order (slot.mu, then token.mu in Notify), and a
// waiter that held both would close a cycle.
template <typename T>
WaitResult WaitSlot(Slot<T>& slot, const tools::CancelTokenPtr& cancel,
                    std::chrono::steady_clock::time_point deadline, std::string& error) {
    tools::CancelToken& token = TokenFor(cancel);
    {
        std::unique_lock<std::mutex> lock(token.Mu());
        while (!slot.done.load(std::memory_order_acquire)) {
            if (token.IsCancelled()) {
                error = "cancelled";
                return WaitResult::kCallerCancelled;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "request timed out";
                return WaitResult::kTimedOut;
            }
            token.Cv().wait_until(lock, deadline);
        }
    }
    std::lock_guard<std::mutex> slot_lock(slot.mu);
    if (slot.error.empty()) return WaitResult::kCompleted;
    error = slot.error;
    return WaitResult::kSlotError;
}

// We send integer ids; a conforming server echoes the id verbatim. Lenient
// anyway: an integer, or a string that parses to the same integer (some
// server SDKs stringify ids). Server-originated requests (notifications and
// their own request ids) must not match, and non-numeric strings cannot.
bool FrameIdMatches(const nlohmann::json& message, int64_t id) {
    if (!message.is_object() || !message.contains("id")) return false;
    // A JSON-RPC REQUEST also carries an "id" (that's what distinguishes it
    // from a notification) -- only "result"/"error" mark this frame as a
    // RESPONSE. Our own id counter and a server's own outbound request-id
    // counter both commonly start at 1, so without this check a
    // server-initiated request (e.g. sampling/createMessage) whose id
    // happens to collide with ours would be mistaken for our answer,
    // completing the slot with whatever "result" a request object doesn't
    // even have (an empty/garbage value) while the real response is ignored.
    if (!message.contains("result") && !message.contains("error")) return false;
    const auto& wire = message.at("id");
    if (wire.is_number_integer()) return wire.get<int64_t>() == id;
    if (wire.is_string()) {
        const std::string& text = wire.get_ref<const std::string&>();
        if (text.empty()) return false;
        std::size_t consumed = 0;
        long long parsed = 0;
        try {
            parsed = std::stoll(text, &consumed);
        } catch (const std::exception&) {
            return false;  // non-numeric string: never our echo
        }
        return consumed == text.size() && static_cast<int64_t>(parsed) == id;
    }
    return false;
}

constexpr const char* kShuttingDown = "MCP connection is shutting down";

// Whether a job's caller still waits for it. A job the worker reaches after
// its caller gave up -- cancelled, or past its deadline while queued behind
// another call -- is never sent: the caller already reported the call as
// failed, so a tools/call run anyway would do its side effects unseen.
struct CallerWait {
    tools::CancelTokenPtr cancel;
    std::chrono::steady_clock::time_point deadline;

    // Empty while the caller waits; else why it stopped.
    std::string Abandoned() const {
        if (cancel != nullptr && cancel->IsCancelled()) return "cancelled";
        if (std::chrono::steady_clock::now() >= deadline) return "request timed out";
        return {};
    }
};

// Case-insensitive substring test for an ASCII header value: media types
// compare without regard to case (RFC 9110).
bool ContainsIgnoringCase(std::string_view haystack, std::string_view needle) {
    const auto lower = [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                       [&](char a, char b) { return lower(a) == lower(b); }) != haystack.end();
}

}  // namespace

// --- transport -------------------------------------------------------------

struct McpConnection::Transport {
    virtual ~Transport() = default;
    // All methods BLOCK the worker thread until they complete their slot.
    virtual void Initialize(Slot<bool>& slot) = 0;
    virtual void Ping(Slot<bool>& slot) = 0;
    // Pages until done, or until `wait`'s caller gives up: every page is a
    // full request, and a caller long gone must not hold the worker.
    virtual void ListTools(Slot<std::vector<ToolListing>>& slot, const CallerWait& wait) = 0;
    virtual void CallTool(const std::string& tool_name, const nlohmann::json& arguments,
                          Slot<nlohmann::json>& slot) = 0;
    // The initialize result's capabilities/instructions, for channel
    // detection. Not worker-thread work: plain reads of state initialize
    // already wrote, ordered by Open's slot-wait.
    virtual std::string ServerCapabilitiesJson() const { return "{}"; }
    virtual std::string Instructions() const { return {}; }
    // Teardown support, called from the DESTROYING thread while the worker may
    // be inside a blocking call: end that call (the stdio child is asked to
    // exit, an http transfer is aborted). Returns the stdio child, whose
    // ownership passes to the caller: it ends the child's life (TerminateAfter),
    // on whatever thread suits it -- the child outlives this transport.
    virtual std::shared_ptr<sidecar::Child> Abort() { return nullptr; }
};

namespace {

// Turns one JSON-RPC response object into a result or an error. A JSON-RPC
// error is reported as an error string, never as a result. Its text is
// server-authored and flows verbatim into logs and the model-visible tool
// result, so it is capped here, at the source.
bool ReadResponse(const nlohmann::json& message, nlohmann::json* result, std::string* error) {
    if (message.contains("error")) {
        const auto& error_obj = message.at("error");
        // Checked, not value(): a non-string "message" degrades to "unknown"
        // rather than throwing on the worker thread.
        std::string server_message =
            error_obj.is_object() && error_obj.contains("message") &&
                    error_obj.at("message").is_string()
                ? error_obj.at("message").get<std::string>()
                : "unknown";
        // Cut on a character boundary, folded, and cut again: a terminal
        // escape must not reach a log or the transcript as sent, the first
        // cut bounds what folding allocates, and the second the cap a bad
        // byte's three-byte U+FFFD could pass.
        const bool cut = server_message.size() > common::kMaxQuotedErrorBytes;
        server_message = common::TruncateUtf8Bytes(
            common::FoldControls(
                common::TruncateUtf8Bytes(server_message, common::kMaxQuotedErrorBytes)),
            common::kMaxQuotedErrorBytes);
        if (cut) server_message += " …[truncated]";
        *error = "MCP server error: " + server_message;
        return false;
    }
    *result = message.contains("result") ? message.at("result") : nlohmann::json::object();
    return true;
}

// The protocol shared by every transport: ping, paged tools/list and
// tools/call are the same JSON-RPC exchanges whether a request travels over
// HTTP or a child's stdio. A transport supplies only the round trip.
class JsonRpcTransport : public McpConnection::Transport {
public:
    explicit JsonRpcTransport(std::int64_t max_list_pages) : max_list_pages_(max_list_pages) {}

    void Ping(Slot<bool>& slot) override {
        nlohmann::json result;
        std::string error;
        // Sequenced: as two arguments of one call, `error` could be copied
        // before Rpc filled it (GCC evaluates right to left), and a failed
        // ping reported no reason at all.
        const bool ok = Rpc("ping", nlohmann::json::object(), &result, &error);
        slot.Complete(ok, std::move(error));
    }

    void ListTools(Slot<std::vector<McpConnection::ToolListing>>& slot,
                   const CallerWait& wait) override {
        std::vector<McpConnection::ToolListing> listings;
        std::string cursor;
        std::string error;
        // Every page's response, together: the listing is kept for the
        // server process's life, so the pages a server sends add up to what
        // it may make us hold.
        std::size_t listed_bytes = 0;
        // tools/list pages with a cursor; most servers never paginate, but a
        // truncated listing would silently hide tools from the model, so the
        // loop is real. Capped: a server that never stops returning
        // nextCursor would otherwise occupy this worker thread forever (each
        // page is individually within the request timeout).
        for (std::int64_t page = 0;; ++page) {
            if (page >= max_list_pages_) {
                slot.Complete(std::nullopt,
                              "MCP tools/list exceeded " + std::to_string(max_list_pages_) +
                                  " pages (the mcp plugin's max_list_pages); refusing further "
                                  "cursors from a possibly broken or malicious server");
                return;
            }
            if (page > 0) {
                if (std::string why = wait.Abandoned(); !why.empty()) {
                    slot.Complete(std::nullopt, std::move(why));
                    return;
                }
            }
            nlohmann::json params = nlohmann::json::object();
            if (!cursor.empty()) params["cursor"] = cursor;
            nlohmann::json result;
            if (!Rpc("tools/list", params, &result, &error)) {
                slot.Complete(std::nullopt, error);
                return;
            }
            listed_bytes += last_response_bytes_;
            if (listed_bytes > kMaxToolListingBytes) {
                slot.Complete(std::nullopt, "MCP tools/list responses exceeded " +
                                                std::to_string(kMaxToolListingBytes) +
                                                " bytes; refusing the rest of the listing");
                return;
            }
            if (!result.contains("tools") || !result.at("tools").is_array()) {
                slot.Complete(std::nullopt, "MCP tools/list response has no tools array");
                return;
            }
            for (const auto& tool : result.at("tools")) {
                // Checked, not value(): a hostile server answering
                // {"name": 42} fails the LISTING with a visible error rather
                // than throwing on the worker thread.
                if (!tool.is_object() || !tool.contains("name") || !tool.at("name").is_string()) {
                    slot.Complete(std::nullopt, "MCP tools/list entry has no string 'name'");
                    return;
                }
                McpConnection::ToolListing listing;
                listing.name = tool.at("name").get<std::string>();
                listing.description =
                    tool.contains("description") && tool.at("description").is_string()
                        ? tool.at("description").get<std::string>()
                        : std::string();
                listing.input_schema = tool.contains("inputSchema") && tool.at("inputSchema").is_object()
                                           ? tool.at("inputSchema")
                                           : nlohmann::json::object();
                listings.push_back(std::move(listing));
            }
            cursor = result.contains("nextCursor") && result.at("nextCursor").is_string()
                         ? result.at("nextCursor").get<std::string>()
                         : std::string();
            if (cursor.empty()) break;
        }
        slot.Complete(std::move(listings), {});
    }

    void CallTool(const std::string& tool_name, const nlohmann::json& arguments,
                  Slot<nlohmann::json>& slot) override {
        nlohmann::json result;
        std::string error;
        if (!Rpc("tools/call", {{"name", tool_name}, {"arguments", arguments}}, &result, &error)) {
            slot.Complete(std::nullopt, error);
            return;
        }
        if (!result.is_object()) {
            slot.Complete(std::nullopt, "MCP server returned an unparseable tool result");
            return;
        }
        slot.Complete(std::move(result), {});
    }

protected:
    // One request/response round trip. False with `error` set on a transport
    // failure or a JSON-RPC error response. Sets last_response_bytes_ to the
    // size of the response it read.
    virtual bool Rpc(const std::string& method, const nlohmann::json& params,
                     nlohmann::json* result, std::string* error) = 0;

    nlohmann::json InitializeParams(const std::string& client_name,
                                    const std::string& client_version) const {
        return {{"protocolVersion", kProtocolVersion},
                {"capabilities", nlohmann::json::object()},
                {"clientInfo", {{"name", client_name}, {"version", client_version}}}};
    }

    // Keeps what the initialize result says about the server, the same for
    // every transport. Missing and mistyped fields degrade to the defaults.
    void RecordInitialize(const nlohmann::json& result) {
        if (result.contains("capabilities") && result.at("capabilities").is_object()) {
            capabilities_ = result.at("capabilities").dump(-1, ' ', false,
                                                           nlohmann::json::error_handler_t::replace);
        }
        if (result.contains("instructions") && result.at("instructions").is_string()) {
            instructions_ = result.at("instructions").get<std::string>();
        }
    }

public:
    std::string ServerCapabilitiesJson() const override { return capabilities_; }
    std::string Instructions() const override { return instructions_; }

protected:
    std::size_t last_response_bytes_ = 0;  // worker thread only

private:
    std::int64_t max_list_pages_;
    std::string capabilities_ = "{}";  // written by Initialize, read after Open's wait
    std::string instructions_;
};

// --- stdio transport: newline-delimited JSON-RPC over a child's stdio ------

// An unterminated line can only be a misbehaving or hostile child: a
// conforming message is newline-framed. Past this, the connection is dropped
// rather than growing the buffer without bound (kMaxStdioLineBytes). The
// reader polls in common::kCancelPollSlice slices, which bound how long
// ~StdioTransport waits for its join.

class StdioTransport final : public JsonRpcTransport {
public:
    StdioTransport(const McpEndpoint& endpoint, std::string client_name,
                   std::string client_version, NotificationSink sink,
                   std::chrono::milliseconds request_timeout, std::int64_t max_list_pages)
        : JsonRpcTransport(max_list_pages),
          argv_(endpoint.argv),
          env_(endpoint.env.begin(), endpoint.env.end()),
          client_name_(std::move(client_name)),
          client_version_(std::move(client_version)),
          sink_(std::move(sink)),
          request_timeout_(request_timeout) {}

    ~StdioTransport() override {
        stopping_.store(true, std::memory_order_release);
        if (reader_.joinable()) reader_.join();
        // A child still held here was never aborted -- the connection failed
        // before teardown could take it. It must not outlive us (Child's
        // destructor kills and reaps the group).
        std::lock_guard<std::mutex> lock(child_mu_);
        child_.reset();
    }

    void Initialize(Slot<bool>& slot) override {
        std::string error;
        if (!Start(error)) {
            slot.Complete(std::nullopt, "MCP initialize failed: could not start the server: " + error);
            return;
        }
        nlohmann::json result;
        if (!Rpc("initialize", InitializeParams(client_name_, client_version_), &result, &error)) {
            slot.Complete(std::nullopt,
                          "MCP initialize failed: server rejected the handshake or died "
                          "during startup: " +
                              error);
            return;
        }
        RecordInitialize(result);
        if (!WriteMessage({{"jsonrpc", "2.0"},
                           {"method", "notifications/initialized"},
                           {"params", nlohmann::json::object()}},
                          error)) {
            slot.Complete(std::nullopt, "MCP initialize failed: " + error);
            return;
        }
        slot.Complete(true, {});
    }

    // Asks the child's whole process group to exit and hands the child to the
    // caller (who gives it its grace period and, past that, kills it). The
    // reader then sees EOF, every pending request fails at once, and the worker
    // unwinds. Only a live process that is still OUR child is signalled.
    // Also refuses every later Start: a handshake still spawning while
    // teardown runs would otherwise leave a child nothing signals.
    std::shared_ptr<sidecar::Child> Abort() override {
        std::shared_ptr<sidecar::Child> child;
        {
            std::lock_guard<std::mutex> lock(child_mu_);
            aborted_ = true;
            child = std::move(child_);
        }
        if (child) child->Signal(SIGTERM);
        return child;
    }

protected:
    bool Rpc(const std::string& method, const nlohmann::json& params, nlohmann::json* result,
             std::string* error) override {
        const std::int64_t id = next_id_++;
        auto pending = std::make_shared<Pending>();
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!closed_reason_.empty()) {
                *error = closed_reason_;
                return false;
            }
            pending_[id] = pending;
        }
        std::string write_error;
        if (!WriteMessage({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}},
                          write_error)) {
            std::lock_guard<std::mutex> lock(mu_);
            pending_.erase(id);
            *error = write_error;
            return false;
        }

        std::unique_lock<std::mutex> lock(mu_);
        const bool answered = cv_.wait_for(lock, request_timeout_, [&] {
            return pending->response.has_value() || !closed_reason_.empty();
        });
        pending_.erase(id);
        if (pending->response) {
            const nlohmann::json message = std::move(*pending->response);
            last_response_bytes_ = pending->bytes;
            lock.unlock();
            return ReadResponse(message, result, error);
        }
        *error = answered ? closed_reason_ : "request timed out";
        return false;
    }

private:
    struct Pending {
        std::optional<nlohmann::json> response;  // guarded by StdioTransport::mu_
        std::size_t bytes = 0;                   // the response line's size
    };

    bool Start(std::string& error) {
        if (argv_.empty()) {
            error = "no command";
            return false;
        }
        // The child inherits the server's environment with the entry's env
        // layered over it, and its PATH decides where the command is found.
        sidecar::LaunchSpec spec;
        spec.env = sidecar::CurrentEnvironment();
        for (const auto& [key, value] : env_) spec.env[key] = value;
        spec.argv = argv_;
        const auto path = spec.env.find("PATH");
        const std::string resolved = sidecar::ResolveOnPath(
            argv_[0], path != spec.env.end() ? std::string_view(path->second) : std::string_view());
        if (resolved.empty()) {
            error = "'" + argv_[0] + "' not found on PATH";
            return false;
        }
        spec.argv[0] = resolved;
        std::error_code cwd_error;
        spec.cwd = std::filesystem::current_path(cwd_error);
        if (cwd_error) spec.cwd = "/";
        // stdout carries the protocol; stdin receives it. stderr is the
        // server's own, so a server's diagnostics land in the harness log.
        spec.pipes = {
            sidecar::PipePlan{sidecar::PipePlan::ChildEnd::kWrite, {{STDOUT_FILENO, false}}},
            sidecar::PipePlan{sidecar::PipePlan::ChildEnd::kRead, {{STDIN_FILENO, false}}},
        };
        spec.cpu_seconds = 0;
        spec.file_size_bytes = 0;
        // One server serves every session: it must not carry the session
        // whose thread happened to start (or restart) it.
        spec.shared = true;

        {
            // Spawned and recorded under child_mu_: an Abort either runs first
            // (and nothing is spawned) or finds the child to signal.
            std::lock_guard<std::mutex> lock(child_mu_);
            if (aborted_) {
                error = kShuttingDown;
                return false;
            }
            sidecar::Launched launched = sidecar::Launch(spec);
            if (!launched.ok) {
                error = launched.spawn_error;
                return false;
            }
            stdout_ = std::move(launched.parent_fds[0]);
            stdin_ = std::move(launched.parent_fds[1]);
#ifdef F_SETNOSIGPIPE
            fcntl(stdin_.get(), F_SETNOSIGPIPE, 1);
#endif
            // Non-blocking: a server that stops reading must not hold the
            // worker past the request timeout (WriteMessage polls).
            if (const int flags = fcntl(stdin_.get(), F_GETFL); flags >= 0) {
                fcntl(stdin_.get(), F_SETFL, flags | O_NONBLOCK);
            }
            child_ = std::make_shared<sidecar::Child>(launched.pid);
        }
        reader_ = std::thread([this] { ReadLoop(); });
        return true;
    }

    bool WriteMessage(const nlohmann::json& message, std::string& error) {
        const std::string line = message.dump() + "\n";
        std::lock_guard<std::mutex> lock(write_mu_);
        // Bounded like the answer it waits for: past the request timeout a
        // server that is not reading is dead to us. A line cut short leaves
        // the stream unusable, so the connection closes.
        const auto deadline = std::chrono::steady_clock::now() + request_timeout_;
        std::size_t written = 0;
        while (written < line.size()) {
            const ssize_t n = ::write(stdin_.get(), line.data() + written, line.size() - written);
            if (n > 0) {
                written += static_cast<std::size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                {
                    std::lock_guard<std::mutex> state(mu_);
                    if (!closed_reason_.empty()) {
                        error = closed_reason_;
                        return false;
                    }
                }
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                if (left <= std::chrono::milliseconds::zero()) {
                    error = "MCP transport error: the server stopped reading its input";
                    Close(error);
                    return false;
                }
                pollfd out{stdin_.get(), POLLOUT, 0};
                (void)::poll(&out, 1, static_cast<int>(std::min(left, kWritePollSlice).count()));
            } else {
                // The pipe is broken, or a line is cut short: the stream is
                // unusable either way.
                error = std::string("MCP transport error: writing to the server failed: ") +
                        std::strerror(errno);
                Close(error);
                return false;
            }
        }
        return true;
    }

    void Close(std::string reason) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_reason_.empty()) closed_reason_ = std::move(reason);
        }
        cv_.notify_all();
    }

    // False when the connection must drop: a line nested past what the
    // parser can take without exhausting the stack.
    bool Dispatch(const std::string& line) {
        if (!llm::JsonDepthWithinLimit(line)) {
            Close("MCP server sent a message nested past " + std::to_string(llm::kMaxJsonDepth) +
                  " levels; connection dropped");
            return false;
        }
        nlohmann::json message = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (!message.is_object()) return true;  // not JSON-RPC; servers print banners
        const bool has_id = message.contains("id") && !message.at("id").is_null();
        if (has_id && !message.contains("method")) {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& [id, pending] : pending_) {
                if (FrameIdMatches(message, id)) {
                    pending->response = std::move(message);
                    pending->bytes = line.size();
                    break;
                }
            }
            cv_.notify_all();
            return true;
        }
        // A notification goes to the sink, which runs on this reader thread
        // and must not block: a slow sink stalls every in-flight request.
        // Server-originated REQUESTS demand a response this client does not
        // model and are ignored.
        if (!has_id && message.contains("method") && sink_) {
            // The wire line itself, as the sink's contract says: no
            // re-serialization to pay, or to throw on bad UTF-8.
            try {
                sink_(line);
            } catch (const std::exception& e) {
                common::DefaultLogger().warn("MCP notification sink threw: {}", e.what());
            } catch (...) {
                common::DefaultLogger().warn("MCP notification sink threw a non-standard "
                                             "exception");
            }
        }
        return true;
    }

    void ReadLoop() {
        std::string buffer;
        // Bytes of `buffer` already searched for a newline: a long line is
        // scanned once as it grows, not from its start at every chunk.
        std::size_t scanned = 0;
        char chunk[sidecar::kPipeReadChunkBytes];
        while (!stopping_.load(std::memory_order_acquire)) {
            pollfd fd{stdout_.get(), POLLIN, 0};
            const int rc = ::poll(&fd, 1, static_cast<int>(common::kCancelPollSlice.count()));
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0) {
                Close("MCP transport error: polling the server failed");
                return;
            }
            if (rc == 0) continue;
            const ssize_t n = ::read(stdout_.get(), chunk, sizeof(chunk));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                Close("MCP server closed its output (the process exited?)");
                return;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
            std::size_t start = 0;
            for (std::size_t end; (end = buffer.find('\n', std::max(start, scanned))) !=
                                  std::string::npos;
                 start = end + 1) {
                if (end > start && !Dispatch(buffer.substr(start, end - start))) return;
            }
            buffer.erase(0, start);
            scanned = buffer.size();
            if (buffer.size() > kMaxStdioLineBytes) {
                Close("MCP server sent an unterminated line over " +
                      std::to_string(kMaxStdioLineBytes) + " bytes; connection dropped");
                return;
            }
        }
    }

    std::vector<std::string> argv_;
    std::map<std::string, std::string> env_;  // pre-interpolated; never logged
    std::string client_name_;
    std::string client_version_;
    NotificationSink sink_;
    std::chrono::milliseconds request_timeout_;

    sidecar::ScopedFd stdin_;
    sidecar::ScopedFd stdout_;
    // The stdio server process. Held until Abort() hands it to the teardown;
    // see ~StdioTransport for the never-aborted case.
    std::mutex child_mu_;
    std::shared_ptr<sidecar::Child> child_;
    bool aborted_ = false;  // guarded by child_mu_
    std::int64_t next_id_ = 1;  // worker thread only

    std::mutex write_mu_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::int64_t, std::shared_ptr<Pending>> pending_;  // guarded by mu_
    std::string closed_reason_;                                 // guarded by mu_
    std::atomic<bool> stopping_{false};
    std::thread reader_;
};

// --- http transport: minimal Streamable HTTP over HttpClient ---------------

class HttpTransport final : public JsonRpcTransport {
public:
    HttpTransport(const McpEndpoint& endpoint, std::string client_name,
                  std::string client_version, std::chrono::milliseconds request_timeout,
                  std::int64_t max_list_pages)
        : JsonRpcTransport(max_list_pages),
          endpoint_(endpoint),
          client_name_(std::move(client_name)),
          client_version_(std::move(client_version)),
          request_timeout_(request_timeout) {}

    void Initialize(Slot<bool>& slot) override {
        nlohmann::json result;
        std::string error;
        if (!Rpc("initialize", InitializeParams(client_name_, client_version_), &result, &error)) {
            slot.Complete(std::nullopt, error);
            return;
        }
        RecordInitialize(result);
        // The session id rides the initialize response headers and must be
        // echoed on every later request.
        session_id_ = response_session_id_;
        if (!Notify("notifications/initialized", error)) {
            slot.Complete(std::nullopt, error);
            return;
        }
        slot.Complete(true, {});
    }

    // Ends the transfer in flight and fails every later one: no process to
    // hand over.
    std::shared_ptr<sidecar::Child> Abort() override {
        aborted_.store(true, std::memory_order_release);
        return nullptr;
    }

protected:
    // Sends one request and extracts the JSON-RPC response with the matching
    // id -- from a JSON body, or from an SSE stream that is aborted the moment
    // the response frame arrives (a server may otherwise keep the stream open
    // long after the answer).
    bool Rpc(const std::string& method, const nlohmann::json& params, nlohmann::json* result,
             std::string* error) override {
        return RpcWithId(method, params, NextId(), result, error);
    }

private:
    int64_t NextId() { return next_id_++; }

    net::HttpRequest BuildRequest(const std::string& body) const {
        net::HttpRequest request;
        request.url = endpoint_.url;
        request.body = body;
        request.request_timeout = request_timeout_;
        // The teardown's abort ends a transfer in flight, so a worker wedged
        // in one leaves at once rather than at the request timeout.
        request.should_abort = [this] { return aborted_.load(std::memory_order_acquire); };
        for (const auto& [key, value] : endpoint_.headers) {
            request.headers.push_back({key, value});
        }
        request.headers.push_back({"Content-Type", "application/json"});
        // Both content types must be accepted: a server may answer a POST
        // with a plain JSON body or with an SSE stream (the python SDK
        // answers SSE).
        request.headers.push_back({"Accept", "application/json, text/event-stream"});
        request.headers.push_back({"MCP-Protocol-Version", kProtocolVersion});
        if (!session_id_.empty()) {
            request.headers.push_back({"mcp-session-id", session_id_});
        }
        return request;
    }

    bool RpcWithId(const std::string& method, const nlohmann::json& params, int64_t id,
                   nlohmann::json* result, std::string* error) {
        const std::string body = nlohmann::json{{"jsonrpc", "2.0"},
                                                {"id", id},
                                                {"method", method},
                                                {"params", params}}
                                    .dump();

        auto slot = std::make_shared<Slot<nlohmann::json>>();
        auto status = std::make_shared<int>(0);
        auto is_sse = std::make_shared<bool>(false);
        auto session_id = std::make_shared<std::string>();
        auto buffer = std::make_shared<std::string>();
        auto parser = std::make_shared<net::SseParser>();
        auto frame_bytes = std::make_shared<std::size_t>(0);
        // Exceptions must never escape into libcurl's C call stack (undefined
        // behavior) -- caught in the chunk sink, stashed here, and converted
        // to the error path once StreamPost has fully unwound.
        auto pending_error = std::make_shared<std::exception_ptr>();

        try {
            session_.StreamPost(
                BuildRequest(body),
                [status, is_sse, session_id](int code,
                                             const std::vector<net::HttpHeader>& headers) {
                    *status = code;
                    // Names arrive verbatim from the wire (libcurl does not
                    // normalize case): compare case-insensitively, the same
                    // rule net::FindHeaderCI is built on.
                    for (const auto& header : headers) {
                        if (net::HeaderNameEquals(header.name, "Content-Type")) {
                            *is_sse = ContainsIgnoringCase(header.value, "text/event-stream");
                        }
                        // A CR/LF in a value libcurl handed back verbatim would
                        // be re-sent as-is on every later request (BuildRequest
                        // below) -- header injection into our OWN outbound
                        // requests, from a server we do not otherwise trust.
                        // Dropped, not stripped-and-kept: the code already
                        // treats an empty session id as "none offered" (both
                        // here and at BuildRequest), so this degrades to that
                        // existing, well-defined path rather than forwarding a
                        // sanitized-but-still-adversarial value.
                        if (net::HeaderNameEquals(header.name, "mcp-session-id") &&
                            header.value.find('\r') == std::string::npos &&
                            header.value.find('\n') == std::string::npos) {
                            *session_id = header.value;
                        }
                    }
                },
                [slot, status, is_sse, session_id, buffer, parser, pending_error, frame_bytes,
                 id](std::string_view chunk) -> bool {
                    if (*is_sse) {
                        // SSE: incremental parse, stop at the response frame.
                        // SseParser::Feed throws on oversized lines; that must
                        // not cross libcurl's C write callback, so it is
                        // stashed and the transfer aborted cleanly.
                        try {
                            for (const auto& frame : parser->Feed(chunk)) {
                                if (frame.data.empty()) continue;
                                if (!llm::JsonDepthWithinLimit(frame.data)) {
                                    throw std::runtime_error("a response frame nested past " +
                                                             std::to_string(llm::kMaxJsonDepth) +
                                                             " levels");
                                }
                                nlohmann::json parsed =
                                    nlohmann::json::parse(frame.data, nullptr, false);
                                if (FrameIdMatches(parsed, id)) {
                                    *frame_bytes = frame.data.size();
                                    slot->Complete(std::move(parsed), {});
                                    return false;  // abort the transfer: we have our answer
                                }
                            }
                        } catch (...) {
                            *pending_error = std::current_exception();
                            return false;
                        }
                        return true;
                    }
                    // Plain JSON: read to completion, bounded like one stdio
                    // message. StreamPost hands every chunk here unbuffered,
                    // so the transport's own body cap never applies: a server
                    // streaming an endless application/json body would grow
                    // this until request_timeout.
                    if (buffer->size() + chunk.size() > kMaxHttpResponseBytes) {
                        *pending_error = std::make_exception_ptr(std::runtime_error(
                            "response body exceeds " + std::to_string(kMaxHttpResponseBytes) +
                            " bytes"));
                        return false;
                    }
                    buffer->append(chunk);
                    return true;
                });
        } catch (const net::HttpError& e) {
            // The abort path lands here too; a completed slot means the
            // response was found, not that anything failed. Read under the
            // slot mutex: Complete() may have run on this thread, but the
            // protocol must not depend on that timing.
            // A sink that stashed its own error aborted the transfer too; that
            // error (below) says what went wrong, "aborted by sink" does not.
            std::lock_guard<std::mutex> lock(slot->mu);
            if (!slot->done && !*pending_error) {
                *error = std::string("MCP transport error: ") + e.what();
                return false;
            }
        }

        // A parse throw stashed by the chunk sink surfaces here, once
        // StreamPost has unwound -- converted to the error path (it is not a
        // net::HttpError, so the catch above never sees it) rather than
        // rethrown: escaping Rpc would only reach the worker's catch-all,
        // leaving the slot incomplete and the caller burning its deadline.
        if (*pending_error) {
            try {
                std::rethrow_exception(*pending_error);
            } catch (const std::exception& e) {
                *error = std::string("MCP transport error: ") + e.what();
                return false;
            }
        }

        if (!session_id->empty()) response_session_id_ = *session_id;

        nlohmann::json message;
        {
            std::lock_guard<std::mutex> lock(slot->mu);
            if (slot->done) {
                message = *slot->value;
                last_response_bytes_ = *frame_bytes;
            } else if (!common::IsSuccessStatus(*status)) {
                *error = "MCP server returned HTTP " + std::to_string(*status) +
                         (buffer->empty()
                              ? std::string()
                              : ": " + common::TruncateUtf8Bytes(
                                           common::FoldControls(common::TruncateUtf8Bytes(
                                               *buffer, common::kMaxErrorSnippetBytes)),
                                           common::kMaxErrorSnippetBytes));
                return false;
            } else if (*is_sse) {
                // The stream ended within the deadline but the matching frame
                // never came: a dedicated message, not the generic
                // "unparseable response" the empty-buffer fallthrough would
                // produce.
                *error = "MCP server closed the stream without a response to request " +
                         std::to_string(id);
                return false;
            } else {
                if (!llm::JsonDepthWithinLimit(*buffer)) {
                    *error = "MCP server returned a response nested past " +
                             std::to_string(llm::kMaxJsonDepth) + " levels";
                    return false;
                }
                message = nlohmann::json::parse(*buffer, nullptr, false);
                if (!message.is_object()) {
                    *error = "MCP server returned an unparseable response";
                    return false;
                }
                // The same rule the SSE and stdio paths apply: only a
                // response to OUR id answers this request. A server-initiated
                // request, or a response to another id, read as ours would
                // complete the call with an empty result and no error.
                if (!FrameIdMatches(message, id)) {
                    *error = "MCP server answered request " + std::to_string(id) +
                             " with a message that is not its response";
                    return false;
                }
                last_response_bytes_ = buffer->size();
            }
        }

        return ReadResponse(message, result, error);
    }

    bool Notify(const std::string& method, std::string& error) {
        const std::string body = nlohmann::json{{"jsonrpc", "2.0"},
                                                {"method", method},
                                                {"params", nlohmann::json::object()}}
                                    .dump();
        try {
            const net::HttpResponse response = session_.Post(BuildRequest(body));
            if (!common::IsSuccessStatus(response.status)) {
                error = "MCP server returned HTTP " + std::to_string(response.status) +
                        " for " + method;
                return false;
            }
            return true;
        } catch (const net::HttpError& e) {
            error = std::string("MCP transport error: ") + e.what();
            return false;
        }
    }

    // One persistent CURL handle for the connection's whole life. All calls
    // run on the single worker thread -- the session's not-thread-safe
    // contract holds by construction, and requests to one host reuse the
    // TCP+TLS connection instead of re-handshaking per call.
    net::HttpSession session_;
    McpEndpoint endpoint_;
    std::string client_name_;
    std::string client_version_;
    std::chrono::milliseconds request_timeout_;
    std::string session_id_;           // worker-thread only
    std::string response_session_id_;  // out-of-band: Rpc records what headers carried
    int64_t next_id_ = 1;
    std::atomic<bool> aborted_{false};  // set by Abort, from the teardown's thread
};

}  // namespace

// --- worker ----------------------------------------------------------------

struct McpConnection::WorkerState {
    // A job runs with `run` true; once the connection is stopped, the jobs
    // still queued are handed false and only complete their slots: nothing
    // reaches a server after teardown began.
    using Job = std::function<void(bool run)>;

    std::mutex mu;
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool stopped = false;
    bool running = false;  // a job is out of the queue and not yet finished
    // Set under mu immediately before Loop returns: Teardown waits on it to
    // JOIN the thread rather than detach (see McpConnection::Teardown).
    bool exited = false;

    enum class Pushed { kQueued, kStopped, kBusy };

    // `idle_only`: queued only when no job runs or waits -- decided under the
    // same lock that queues it, so no call can slip in ahead.
    Pushed Push(Job job, bool idle_only = false) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (stopped) return Pushed::kStopped;  // teardown: the caller completes its slot
            if (idle_only && (running || !jobs.empty())) return Pushed::kBusy;
            jobs.push_back(std::move(job));
        }
        cv.notify_all();
        return Pushed::kQueued;
    }

    // The thread lambda holds the shared_ptrs to this state and to the
    // transport, so even a detached exit after a wedged blocking call leaves
    // everything alive. Loop touches nothing else.
    void Loop() {
        std::unique_lock<std::mutex> lock(mu);
        for (;;) {
            cv.wait(lock, [this] { return stopped || !jobs.empty(); });
            if (jobs.empty()) {
                if (stopped) break;
                continue;
            }
            Job job = std::move(jobs.front());
            jobs.pop_front();
            const bool run = !stopped;
            running = true;
            lock.unlock();
            try {
                job(run);
            } catch (const std::exception& e) {
                // Submit's wrapper completes the slot itself; this is the
                // last line against std::terminate from this thread.
                minimal::common::DefaultLogger().error("MCP connection job threw: {}",
                                                       e.what());
            } catch (...) {
                minimal::common::DefaultLogger().error(
                    "MCP connection job threw a non-standard exception");
            }
            lock.lock();
            running = false;
        }
        exited = true;
        cv.notify_all();
    }
};

namespace {

// Completes the slot unless the job already did: a job that completed its
// slot and then threw must not overwrite the answer its caller may be reading.
template <typename T>
void CompleteOnce(Slot<T>& slot, std::string error) {
    if (!slot.done.load(std::memory_order_acquire)) slot.Complete(std::nullopt, std::move(error));
}

// Submits `work` (called with the slot, on the worker) and guarantees the slot
// completes whatever happens to it: skipped because the caller gave up while it
// was queued, dropped by a stopped worker, refused because teardown already won
// the race, or thrown out of -- a caller must never burn its full deadline on a
// completion that cannot come. Each path notifies the caller's token after the
// slot mutex is released, the lock discipline WaitSlot documents.
// False only for an `idle_only` job refused because the worker is busy: the
// slot is then untouched and nothing was sent.
template <typename Worker, typename T, typename Work>
bool Submit(Worker& worker, const std::shared_ptr<Slot<T>>& slot, const CallerWait& wait,
            Work work, bool idle_only = false) {
    auto job = [slot, wait, work = std::move(work)](bool run) mutable {
        std::string skipped = run ? wait.Abandoned() : std::string(kShuttingDown);
        if (!skipped.empty()) {
            if (run && wait.cancel != nullptr && wait.cancel->IsCancelled()) {
                std::lock_guard<std::mutex> lock(slot->mu);
                slot->skipped_for_cancel = true;
            }
            slot->Complete(std::nullopt, std::move(skipped));
        } else {
            try {
                work(*slot);
            } catch (const std::exception& e) {
                CompleteOnce(*slot, std::string("MCP connection error: ") + e.what());
            } catch (...) {
                CompleteOnce(*slot, "MCP connection error");
            }
        }
        TokenFor(wait.cancel).Notify();
    };
    const auto pushed = worker.Push(std::move(job), idle_only);
    if (pushed == Worker::Pushed::kQueued) return true;
    if (pushed == Worker::Pushed::kBusy) return false;
    slot->Complete(std::nullopt, kShuttingDown);
    TokenFor(wait.cancel).Notify();
    return true;  // completed with the refusal: the caller reads it as any answer
}

}  // namespace

// --- McpConnection ----------------------------------------------------------

namespace {

// Every thread a connection starts, process-wide: one a teardown detached
// outlives its connection. Held by every thread's Hold, so one past the
// shutdown's bound counts down into a live object, whatever the exit has
// destroyed.
const std::shared_ptr<common::InFlight>& ConnectionThreads() {
    static const auto threads = std::make_shared<common::InFlight>();
    return threads;
}

}  // namespace

bool McpConnection::WaitForThreads(std::chrono::milliseconds bound) {
    return ConnectionThreads()->WaitIdle(bound);
}

McpConnection::McpConnection(std::shared_ptr<WorkerState> worker,
                             std::shared_ptr<Transport> transport, std::thread loop)
    : worker_(std::move(worker)), transport_(std::move(transport)), loop_(std::move(loop)) {}

McpConnection::~McpConnection() { Teardown(); }

void McpConnection::Teardown() {
    if (!worker_) return;
    // Stop the worker FIRST, so no queued job starts against a transport being
    // torn down (the jobs left complete their slots unrun), then abort the
    // transport: killing the stdio child is what lets a wedged blocking call
    // end, so the worker and the child it holds unwind instead of lingering.
    // Abort also refuses any later spawn, so a handshake racing this cannot
    // leave a child behind.
    bool joined = false;
    {
        std::lock_guard<std::mutex> lock(worker_->mu);
        worker_->stopped = true;
    }
    std::shared_ptr<sidecar::Child> child = transport_->Abort();
    // Notify BEFORE waiting: the worker's Loop() parks on this same cv with
    // predicate (stopped || !jobs.empty()), and nothing else wakes it once
    // Abort() has already run (Abort only kills the child; it does not touch
    // this cv). Notifying after the wait_for below is a guaranteed miss, not
    // a race -- the wait always times out, `joined` is always false, and
    // every teardown takes the detach branch this grace window exists to
    // avoid.
    worker_->cv.notify_all();
    {
        std::unique_lock<std::mutex> lock(worker_->mu);
        // JOIN, never blind-detach, whenever the worker exits in time: a
        // detached worker that unwinds late deletes the transport on its own
        // thread, possibly after main() has returned. Abort() ends a stdio
        // call almost at once (the reader sees EOF and fails every pending
        // request), and an http call is bounded by its request timeout, so
        // the grace only has to cover a worker leaving a call in flight.
        joined = worker_->cv.wait_for(lock, kWorkerJoinGrace,
                                      [this] { return worker_->exited; });
    }
    if (loop_.joinable()) {
        if (joined) {
            loop_.join();
            // The child is ours to reap NOW, on this thread: nothing else
            // waits for it, and nothing outlives this call.
            if (child) child->TerminateAfter(kChildTerminateGrace);
        } else {
            // Wedged past the grace: detach, never join. The thread references
            // only shared_ptr-held state, so it exits safely whenever its
            // call returns -- the abort above ends it. The child gets a
            // detached escalation watcher, since this thread is done waiting.
            // Both are counted until their last act (WaitForThreads): they
            // run this plugin's code and log, so the plugin's shutdown waits
            // for them before the exit destroys what they touch.
            if (child) {
                try {
                    std::thread([child, hold = common::InFlight::Hold(ConnectionThreads())]() mutable {
                        child->TerminateAfter(kChildTerminateGrace);
                        child.reset();
                        hold.Release();
                    }).detach();
                } catch (const std::system_error&) {
                    // No thread for the escalation: the child had SIGTERM,
                    // and ~Child kills what is left when the last owner goes.
                }
            }
            loop_.detach();
        }
    }
    worker_.reset();
}

std::unique_ptr<McpConnection> McpConnection::Open(const McpEndpoint& endpoint,
                                                   const McpLimits& limits,
                                                   const std::string& client_name,
                                                   const std::string& client_version,
                                                   Failure& error,
                                                   const NotificationSink& sink) {
    std::shared_ptr<Transport> transport;
    if (endpoint.transport == McpTransport::Stdio) {
        if (endpoint.argv.empty() || endpoint.argv[0].empty()) {
            error.message = "MCP stdio endpoint has no command";
            return nullptr;
        }
        transport = std::make_shared<StdioTransport>(endpoint, client_name, client_version, sink,
                                                     limits.request, limits.max_list_pages);
    } else {
        if (endpoint.url.empty()) {
            error.message = "MCP http endpoint has no url";
            return nullptr;
        }
        transport = std::make_shared<HttpTransport>(endpoint, client_name, client_version,
                                                    limits.request, limits.max_list_pages);
    }

    auto worker = std::make_shared<WorkerState>();
    // Counted from before it starts to its last act, after its captures --
    // the transport's release can join a reader and log (WaitForThreads).
    std::thread loop;
    try {
        loop = std::thread([worker, transport,
                            hold = common::InFlight::Hold(ConnectionThreads())]() mutable {
            worker->Loop();
            worker.reset();
            transport.reset();
            hold.Release();
        });
    } catch (const std::system_error& e) {
        // Nothing started yet: no child, no handshake to tear down.
        error.message = std::string("MCP connection could not start its worker thread: ") +
                        e.what();
        return nullptr;
    }

    auto connection = std::unique_ptr<McpConnection>(new McpConnection(
        std::move(worker), transport, std::move(loop)));
    connection->request_timeout_ = limits.request;

    // The initialize handshake runs on the worker under the connect deadline.
    // A token nobody cancels: the handshake has only the deadline.
    auto slot = std::make_shared<Slot<bool>>();
    auto token = std::make_shared<tools::CancelToken>();
    const CallerWait wait{token, std::chrono::steady_clock::now() + limits.connect};
    Submit(*connection->worker_, slot, wait,
           [transport](Slot<bool>& s) { transport->Initialize(s); });
    const WaitResult initialized = WaitSlot(*slot, token, wait.deadline, error.message);
    if (initialized != WaitResult::kCompleted) {
        // WaitSlot's own "request timed out" would not say which request.
        if (initialized == WaitResult::kTimedOut || error.message.empty()) {
            error.message = "MCP initialize timed out";
        }
        connection->Teardown();
        return nullptr;
    }
    return connection;
}

std::string McpConnection::ServerCapabilitiesJson() const {
    return transport_->ServerCapabilitiesJson();
}

std::string McpConnection::Instructions() const { return transport_->Instructions(); }


bool McpConnection::Ping(const tools::CancelTokenPtr& cancel, Failure& error) {
    auto slot = std::make_shared<Slot<bool>>();
    const CallerWait wait{cancel, std::chrono::steady_clock::now() + request_timeout_};
    Submit(*worker_, slot, wait, [transport = transport_](Slot<bool>& s) { transport->Ping(s); });
    const bool completed =
        WaitSlot(*slot, cancel, wait.deadline, error.message) == WaitResult::kCompleted;
    if (!completed) return false;
    std::lock_guard<std::mutex> lock(slot->mu);
    return slot->value.value_or(false);
}

std::optional<bool> McpConnection::PingIfIdle(Failure& error) {
    auto slot = std::make_shared<Slot<bool>>();
    const CallerWait wait{nullptr, std::chrono::steady_clock::now() + request_timeout_};
    if (!Submit(
            *worker_, slot, wait, [transport = transport_](Slot<bool>& s) { transport->Ping(s); },
            /*idle_only=*/true)) {
        return std::nullopt;
    }
    if (WaitSlot(*slot, nullptr, wait.deadline, error.message) != WaitResult::kCompleted) {
        return false;
    }
    std::lock_guard<std::mutex> lock(slot->mu);
    return slot->value.value_or(false);
}

std::optional<std::vector<McpConnection::ToolListing>> McpConnection::ListTools(
        const tools::CancelTokenPtr& cancel, Failure& error) {
    auto slot = std::make_shared<Slot<std::vector<ToolListing>>>();
    const CallerWait wait{cancel, std::chrono::steady_clock::now() + request_timeout_};
    Submit(*worker_, slot, wait, [transport = transport_, wait](Slot<std::vector<ToolListing>>& s) {
        transport->ListTools(s, wait);
    });
    if (WaitSlot(*slot, cancel, wait.deadline, error.message) != WaitResult::kCompleted) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(slot->mu);
    return std::move(*slot->value);
}

McpCallOutcome McpConnection::CallTool(std::string_view tool_name, const nlohmann::json& arguments,
                                       const tools::CancelTokenPtr& cancel) {
    McpCallOutcome outcome;
    auto slot = std::make_shared<Slot<nlohmann::json>>();
    const CallerWait wait{cancel, std::chrono::steady_clock::now() + request_timeout_};
    Submit(*worker_, slot, wait,
           [transport = transport_, name = std::string(tool_name),
            arguments](Slot<nlohmann::json>& s) { transport->CallTool(name, arguments, s); });
    std::string error;
    const WaitResult waited = WaitSlot(*slot, cancel, wait.deadline, error);
    if (waited != WaitResult::kCompleted) {
        outcome.error = std::move(error);
        if (outcome.error.empty()) outcome.error = "MCP call failed";
        // The typed form of the cancel case (was: error == "cancelled"). A
        // job the worker dropped because its caller cancelled while it was
        // queued completes the slot with an error first: still the caller's
        // cancel, never a sign the connection is dead. Read from the slot,
        // not the token: a token that fires after a timeout was decided
        // would pass a wedged connection off as alive.
        bool skipped_for_cancel = false;
        if (waited == WaitResult::kSlotError) {
            std::lock_guard<std::mutex> lock(slot->mu);
            skipped_for_cancel = slot->skipped_for_cancel;
        }
        outcome.caller_cancelled = waited == WaitResult::kCallerCancelled || skipped_for_cancel;
        return outcome;
    }
    {
        std::lock_guard<std::mutex> lock(slot->mu);
        outcome.result = std::move(*slot->value);
    }
    outcome.ok = true;
    return outcome;
}

}  // namespace minimal::mcp
