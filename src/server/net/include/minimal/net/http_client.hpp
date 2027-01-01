#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "minimal/common/http_status.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/net_policy.hpp"
#include "minimal/net/policy.hpp"

namespace minimal::net {

struct HttpHeader {
    std::string name, value;
};

// The proxy libcurl's environment rules pick for a `scheme` URL to `host`
// (lowercase, IPv6 without brackets), or "" for a direct connection. The
// rules are libcurl's own: a host no_proxy/NO_PROXY names (`*`, a domain
// and its subdomains, an address or CIDR range) goes direct; otherwise
// `<scheme>_proxy`, its uppercase form (never HTTP_PROXY, which a CGI
// request header can set), then all_proxy/ALL_PROXY. A variable set but
// empty means no proxy.
std::string EnvironmentProxyFor(std::string_view scheme, std::string_view host);

// Case-insensitive header lookup -- the one piece of HttpClient logic that's
// pure enough to unit test without a real transport.
std::optional<std::string> FindHeaderCI(const std::vector<HttpHeader>& headers, std::string_view name);

// The pairwise compare FindHeaderCI is built on, exposed for callers (e.g. a
// streaming callback's own per-response header vector) that need to compare
// header names directly rather than look one up in an assembled HttpResponse.
bool HeaderNameEquals(std::string_view a, std::string_view b);

// A stored response's validators: what a conditional GET sends back
// (If-None-Match / If-Modified-Since) so an unchanged document answers 304
// with no body. Either may be empty; both empty = an unconditional request.
struct HttpValidators {
    std::string etag;           // the ETag response header, verbatim
    std::string last_modified;  // the Last-Modified response header, verbatim
    bool empty() const { return etag.empty() && last_modified.empty(); }
    // A 304's validators applied to the stored ones: each one the 304 names
    // replaces its stored twin, one it leaves out stands -- a 304 updates the
    // stored header fields it carries (RFC 9111 4.3.4), not the whole set.
    void Update(const HttpValidators& answered) {
        if (!answered.etag.empty()) etag = answered.etag;
        if (!answered.last_modified.empty()) last_modified = answered.last_modified;
    }
};

struct HttpRequest {
    std::string url;
    std::vector<HttpHeader> headers;
    std::string body;
    std::chrono::milliseconds connect_timeout = common::kDefaultConnectTimeout;
    std::chrono::milliseconds request_timeout{0};  // 0 = uncapped; caps the WHOLE transfer in every mode
    std::chrono::milliseconds idle_timeout{0};     // 0 = disabled; StreamPost() only
    // Idle limit applied until the first response byte arrives (the server may
    // be prefilling); 0 = idle_timeout throughout. StreamPost() only.
    std::chrono::milliseconds first_byte_timeout{0};
    // Optional CURLOPT_RESOLVE entries ("host:port:addr"). For callers that
    // have ALREADY resolved and vetted the host themselves (the tools-web SSRF
    // policy passes the addresses its check validated): the transfer connects
    // to the pinned addresses instead of letting libcurl re-resolve, so
    // check-time and connect-time resolution cannot disagree (DNS rebinding
    // TOCTOU). A pinned request never goes through a proxy, the
    // environment's included: a proxy would resolve the host itself. Empty by
    // default -- libcurl resolves normally.
    std::vector<std::string> pinned_resolves;
    // Optional: the proxy this request goes through, and no other -- the
    // environment's no_proxy exempts nothing from it. For a caller that
    // decided the route itself (EnvironmentProxyFor) and must not have
    // libcurl decide differently. Never with pinned_resolves (a proxy
    // resolves the host itself): both set is HttpError{LocalFailure}. Empty
    // by default -- libcurl applies the environment's proxy settings.
    std::string proxy;
    // Polled by libcurl's progress callback (at least ~1/s, bytes or not);
    // true aborts the transfer with HttpError{Cancelled}. Every mode: a
    // buffered download a shutdown is waiting on stops too.
    std::function<bool()> should_abort;
    // Get()/StreamGet()/Post(): the body's cap, in bytes; 0 =
    // kMaxResponseBodyBytes (net/policy.hpp), Post's kMaxPostBodyBytes. For a
    // caller whose document is known to be larger than a model catalog -- a
    // third-party dataset of every model -- and that names its own bound
    // rather than reading without one, or one whose answer is known to be
    // small (a search API's).
    std::size_t max_response_bytes = 0;
    // Get()/StreamGet() only: makes the request conditional on the document
    // having changed since these validators were stored. An unchanged one answers
    // HttpResponse::not_modified() with an empty body; the caller keeps what
    // it stored, and its validators updated by the 304's own
    // (HttpValidators::Update: per field, never the whole set).
    HttpValidators validators;
};

struct HttpResponse {
    int status = 0;
    // Full body for Post() and Get(); unused by StreamPost(), and by
    // StreamGet() for a 2xx response, whose sink had it. DECODED: every
    // buffered request accepts whatever content encodings this libcurl
    // decodes (gzip, br, ...), and a body cap counts decoded bytes, so a
    // small compressed answer cannot expand past it.
    std::string body;
    std::vector<HttpHeader> headers;

    // A conditional Get()'s "unchanged" answer (304).
    bool not_modified() const { return status == common::kHttpNotModified; }
    // What to store with the body for the next conditional Get().
    HttpValidators validators() const;
};

// Split by whether the same request can succeed when sent again, because that
// is the question every caller's retry decision asks:
//   ConnectFailed        no connection: refused, DNS, proxy. Transient.
//   TlsHandshakeFailed   the TLS handshake broke off. Transient.
//   TlsCertificateError  a certificate was refused or unusable: verification,
//                        hostname, CA bundle, client cert, pinned key.
//                        Recurs on every attempt.
//   Timeout              connect, total, or idle limit. Transient.
//   Cancelled            the caller's own abort (should_abort, or a sink).
//   TransferFailed       the exchange broke mid-way (send/receive error,
//                        empty reply, HTTP/2 stream reset) -- and any curl
//                        failure not named elsewhere. Transient.
//   LocalFailure         this side refused before or during the exchange: a
//                        malformed URL or header, a body past its cap, an
//                        option or TLS engine this build rejects, an
//                        allocation or init failure. Recurs on every attempt.
enum class HttpErrorKind {
    ConnectFailed,
    TlsHandshakeFailed,
    TlsCertificateError,
    Timeout,
    Cancelled,
    TransferFailed,
    LocalFailure,
};

// A buffered response past its cap -- HttpRequest::max_response_bytes, else
// kMaxResponseBodyBytes (GET), or kMaxPostBodyBytes (Post) -- aborts with
// HttpError{LocalFailure} rather than buffering unboundedly (net/policy.hpp).

// Transport-level failure only -- a non-2xx status is NOT an error here. It
// comes back via HttpResponse::status so the caller can classify it against
// whatever error-category scheme it needs, using the body and headers too.
class HttpError : public std::runtime_error {
public:
    HttpError(HttpErrorKind kind, const std::string& message) : std::runtime_error(message), kind_(kind) {}

    HttpErrorKind kind() const { return kind_; }

private:
    HttpErrorKind kind_;
};

// Return false to abort the transfer -- HttpClient throws HttpError{Cancelled}
// rather than a generic transport error. Mirrors StreamEventSink one layer up:
// the abort propagates through libcurl's C write callback (a short byte count,
// yielding CURLE_WRITE_ERROR). A sink that throws instead never unwinds
// through libcurl: the transfer is failed, and the sink's own exception
// propagates out of StreamPost/StreamGet once curl has returned.
using HttpBodyChunkSink = std::function<bool(std::string_view chunk)>;

// Fires once, when status and headers are fully known but before the first
// on_chunk() call -- libcurl always completes headers before delivering body
// bytes for a given response.
using HttpHeadersReadySink = std::function<void(int status, const std::vector<HttpHeader>& headers)>;

// Stateless: every call opens and tears down its own CURL handle, so a shared
// HttpClient value has no data race across concurrent calls. That's what lets
// a caller hold one as a plain member without violating LlmProvider's
// "no mutable state across calls" contract.
class HttpClient {
public:
    HttpResponse Post(const HttpRequest& request) const;

    // GET with a buffered response body. Same timeout semantics as Post():
    // request_timeout > 0 caps the whole transfer, 0 is uncapped. The body is
    // buffered (bounded by request.max_response_bytes, else an internal 8 MiB
    // cap -- larger responses throw HttpError{LocalFailure}). Used by model
    // catalogs (track N).
    HttpResponse Get(const HttpRequest& request) const;

    // Get() with a 2xx response's body handed to `on_chunk` as it arrives,
    // never held whole: for a document of megabytes that the caller reads as
    // it comes (BodyPipe). Everything else is Get()'s -- the cap (counted
    // decoded, over all the chunks), the timeouts, should_abort, the
    // validators and the 304 -- and any other status's body is buffered in
    // HttpResponse::body, as Get() buffers it, for the caller's error
    // report. The sink's false aborts with HttpError{Cancelled}; what it
    // throws reaches the caller once curl has returned.
    HttpResponse StreamGet(const HttpRequest& request, const HttpBodyChunkSink& on_chunk) const;

    // DELETE, carrying request.body when it is non-empty (dbgd's session
    // close takes its on_exit disposition there). Exists for method-exact
    // remote routes (e.g. the windbg tool closing a dbgd session); same
    // timeout semantics as Post()/Get().
    HttpResponse Delete(const HttpRequest& request) const;

    HttpResponse StreamPost(const HttpRequest& request, const HttpHeadersReadySink& on_headers,
                            const HttpBodyChunkSink& on_chunk) const;
};

// One CURL handle, reused across transfers: the connection cache lives in the
// handle, so consecutive requests to the same host ride one TCP+TLS
// connection (keep-alive, session resumption) instead of paying a full
// handshake per call. The MCP http transport -- one serialized worker thread
// making many requests to one URL -- is exactly this shape; HttpClient's
// per-call handles are right for providers, which stream for free minutes
// apart and must stay usable from many threads.
//
// NOT thread-safe: one thread at a time, by contract. State is reset after
// EVERY transfer -- success, transport failure, or sink abort -- so a
// poisoned transfer cannot leak into the next one. Response code and
// semantics are identical to HttpClient's. A request with pinned_resolves is
// refused (HttpError{LocalFailure}): the reset keeps the handle's DNS cache,
// where a pin would outlive its transfer.
class HttpSession {
public:
    HttpSession();
    ~HttpSession();
    HttpSession(const HttpSession&) = delete;
    HttpSession& operator=(const HttpSession&) = delete;

    HttpResponse Post(const HttpRequest& request) const;
    HttpResponse StreamPost(const HttpRequest& request, const HttpHeadersReadySink& on_headers,
                             const HttpBodyChunkSink& on_chunk) const;

private:
    // The curl easy handle, type-erased: libcurl's CURL typedef differs
    // across platforms (void* on some, a struct pointer on others), and this
    // public header must stay curl-free (curl is a PRIVATE dependency;
    // plugins include llm headers). The implementation casts.
    void* handle_ = nullptr;  // never null after the constructor
};

}  // namespace minimal::net
