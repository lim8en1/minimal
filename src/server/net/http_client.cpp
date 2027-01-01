#include "minimal/net/http_client.hpp"
#include "minimal/net/curl_error.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <exception>
#include <limits>
#include <vector>

#include <curl/curl.h>

#include <sys/socket.h>
#if defined(__linux__)
#include <linux/sockios.h>
#include <sys/ioctl.h>
#endif

#include "minimal/common/http_status.hpp"
#include "minimal/common/units.hpp"
#include "minimal/common/utf8.hpp"
#include "minimal/net/policy.hpp"

namespace minimal::net {

bool HeaderNameEquals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

namespace {

void EnsureGlobalInit() {
    struct CurlGlobalInit {
        CurlGlobalInit() { curl_global_init(CURL_GLOBAL_DEFAULT); }
        ~CurlGlobalInit() { curl_global_cleanup(); }
    };
    static CurlGlobalInit init;
}

struct CurlHandle {
    CURL* handle = curl_easy_init();
    CurlHandle() = default;
    ~CurlHandle() {
        if (handle) curl_easy_cleanup(handle);
    }
    CurlHandle(const CurlHandle&) = delete;
    CurlHandle& operator=(const CurlHandle&) = delete;
};

struct SListGuard {
    curl_slist* list = nullptr;
    ~SListGuard() {
        if (list) curl_slist_free_all(list);
    }
};

// Skips the "HTTP/x.y NNN ..." status line and the blank line terminating the
// header block; parses everything else as "Name: value".
bool ParseHeaderLine(std::string_view line, HttpHeader& out) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    if (line.empty()) return false;
    auto colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    std::string_view value = line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
    out.name = std::string(line.substr(0, colon));
    out.value = std::string(value);
    return true;
}

enum class Mode { Blocking, Streaming, Get, Delete };

// The blocking path accumulates the whole response body in memory before
// returning it, so an endpoint (typically a proxy) that streams an endless or
// mislabelled body would grow that string without bound (kMaxPostBodyBytes).
// Enforced in WriteCallback rather than only via
// CURLOPT_MAXFILESIZE_LARGE, because the libcurl option is advisory unless the
// server states a Content-Length -- a chunked response would sail past it.

struct TransferState {
    Mode mode = Mode::Blocking;
    CURL* handle = nullptr;
    HttpResponse response;
    const HttpHeadersReadySink* on_headers = nullptr;
    const HttpBodyChunkSink* on_chunk = nullptr;
    bool headers_ready_fired = false;
    bool cancelled_by_sink = false;
    const std::function<bool()>* should_abort = nullptr;
    bool cancelled_by_abort = false;
    bool body_exceeded_cap = false;
    // The buffered body's cap: Get's (the request's own, else
    // kMaxResponseBodyBytes) or Post's (the request's own, else
    // kMaxPostBodyBytes) or DELETE's kMaxPostBodyBytes. A streamed
    // Get's body is held to it too, counted as it passes to the sink.
    std::size_t body_cap = kMaxPostBodyBytes;
    std::size_t body_bytes = 0;
    // A streamed Get's (StreamGet), decided at its first body byte: whether
    // the body goes to on_chunk -- a 2xx one -- or is buffered for the
    // caller's error report.
    bool body_to_sink = false;
    bool body_started = false;

    // Idle-timeout bookkeeping -- StreamPost() only. BOTH directions count as
    // progress: the callback used to look at downloads only, so the entire
    // upload phase of a streaming POST ran with dlnow == 0 and a multi-MB
    // request body on a modest uplink was killed at the idle timeout as
    // "stalled" -- classified retryable, failed identically until the retries
    // ran out.
    std::chrono::milliseconds idle_timeout{0};
    std::chrono::milliseconds first_byte_timeout{0};
    bool saw_response_byte = false;
    bool first_byte_timed_out = false;  // which limit aborted, for the message
    std::chrono::steady_clock::time_point last_progress = std::chrono::steady_clock::now();
    curl_off_t last_dlnow = 0;
    curl_off_t last_ulnow = 0;
    // The kernel's view of the upload, not just curl's: see KernelSendQueueBytes.
    // The socket is recorded by SockOptCallback when libcurl creates it --
    // CURLINFO_ACTIVESOCKET answers CURL_SOCKET_BAD until the transfer is
    // over, so asking for it from the progress callback probed nothing.
    curl_socket_t socket = CURL_SOCKET_BAD;
    long last_send_queue = -1;

    // Response-header bookkeeping -- the same bound-in-bytes story the body
    // caps tell. A header firehose advances no dlnow, so the idle timeout was
    // its only bound: up to a full idle window of line-rate header data in
    // RAM from a misbehaving proxy.
    std::size_t header_bytes = 0;
    bool headers_exceeded_cap = false;

    // CURLOPT_ERRORBUFFER: curl's own account of a failure, which names the
    // cause where curl_easy_strerror names only the code. Set on the handle
    // for this transfer alone (see ErrorBufferScope).
    char error_buffer[CURL_ERROR_SIZE] = {};

    // What a callback threw (a sink, should_abort, an allocation). An
    // exception must not unwind through libcurl's C frames, so the callback
    // stores it, fails the transfer, and the caller rethrows it after
    // curl_easy_perform returns.
    std::exception_ptr callback_error;
};

// The handle must not keep a pointer into a TransferState that is gone: a
// reused handle (HttpSession) outlives it, and curl may write the buffer at
// any later call on the handle, cleanup included.
struct ErrorBufferScope {
    CURL* handle;
    ErrorBufferScope(CURL* handle_in, char* buffer) : handle(handle_in) {
        curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, buffer);
    }
    ~ErrorBufferScope() { curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, nullptr); }
    ErrorBufferScope(const ErrorBufferScope&) = delete;
    ErrorBufferScope& operator=(const ErrorBufferScope&) = delete;
};

// Called lazily on the first body byte rather than by detecting the blank
// header-terminator line: libcurl always finishes delivering headers before
// the first write callback for the same response, so this is equivalent and
// avoids relying on exact blank-line framing.
void MaybeFireHeadersReady(TransferState& state) {
    if (state.headers_ready_fired || state.mode != Mode::Streaming || !state.on_headers) return;
    long status = 0;
    curl_easy_getinfo(state.handle, CURLINFO_RESPONSE_CODE, &status);
    state.response.status = static_cast<int>(status);
    (*state.on_headers)(state.response.status, state.response.headers);
    state.headers_ready_fired = true;
}


std::size_t OnHeader(TransferState& state, char* buffer, std::size_t total) {
    state.header_bytes += total;
    if (state.header_bytes > kMaxHeaderBytes) {
        state.headers_exceeded_cap = true;
        return 0;  // short count -> CURLE_WRITE_ERROR, named below
    }
    HttpHeader header;
    if (ParseHeaderLine(std::string_view(buffer, total), header)) {
        state.response.headers.push_back(std::move(header));
    }
    return total;
}

std::size_t OnBody(TransferState& state, char* ptr, std::size_t total) {
    if (state.mode != Mode::Streaming) {
        // Blocking and Get both buffer the full body -- unless a StreamGet
        // hands a 2xx one to its sink. (Mode::Get originally fell into the
        // streaming branch here, silently dropping every GET response body --
        // the bug the loopback transport test exists to catch.) The cap is
        // per mode: completions (Post) may legitimately be large, catalogs
        // (Get) are small JSON unless the request names its own bound.
        if (state.body_bytes + total > state.body_cap) {
            state.body_exceeded_cap = true;
            return 0;  // short count -> CURLE_WRITE_ERROR, classified below
        }
        state.body_bytes += total;
        if (!state.body_started) {
            state.body_started = true;
            long status = 0;
            curl_easy_getinfo(state.handle, CURLINFO_RESPONSE_CODE, &status);
            state.body_to_sink =
                state.on_chunk != nullptr && common::IsSuccessStatus(static_cast<int>(status));
        }
        if (!state.body_to_sink) {
            state.response.body.append(ptr, total);
            return total;
        }
        if (!(*state.on_chunk)(std::string_view(ptr, total))) {
            state.cancelled_by_sink = true;
            return 0;  // short count -> CURLE_WRITE_ERROR
        }
        return total;
    }
    MaybeFireHeadersReady(state);
    if (state.on_chunk && !(*state.on_chunk)(std::string_view(ptr, total))) {
        state.cancelled_by_sink = true;
        return 0;  // short count -> CURLE_WRITE_ERROR
    }
    return total;
}

// The C entry points: each contains its body's throw (see callback_error).
std::size_t HeaderCallback(char* buffer, std::size_t size, std::size_t nitems, void* userdata) {
    auto& state = *static_cast<TransferState*>(userdata);
    try {
        return OnHeader(state, buffer, size * nitems);
    } catch (...) {
        state.callback_error = std::current_exception();
        return 0;  // short count -> CURLE_WRITE_ERROR
    }
}

std::size_t WriteCallback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto& state = *static_cast<TransferState*>(userdata);
    try {
        return OnBody(state, ptr, size * nmemb);
    } catch (...) {
        state.callback_error = std::current_exception();
        return 0;  // short count -> CURLE_WRITE_ERROR
    }
}

// libcurl hands the socket over right after creating it. This is the only way
// to learn it DURING a transfer: CURLINFO_ACTIVESOCKET answers
// CURL_SOCKET_BAD until the transfer finishes, so the send-queue probe below
// -- asking for the socket from the progress callback -- measured nothing at
// all, on every one of a transfer's callbacks. Nothing about the socket is
// changed here; only the descriptor is recorded.
int SockOptCallback(void* clientp, curl_socket_t curlfd, curlsocktype purpose) {
    if (purpose == CURLSOCKTYPE_IPCXN) {
        static_cast<TransferState*>(clientp)->socket = curlfd;
    }
    return CURL_SOCKOPT_OK;
}

// Bytes the kernel still holds in the transfer's socket send queue -- unsent
// plus unacknowledged -- or -1 when it cannot say (not connected yet, or a
// platform without the query). ulnow only counts bytes curl has handed to the
// kernel; with Linux send-buffer autotuning (up to tcp_wmem's 4 MiB max) the
// kernel accepts most of a multi-MB body at once, ulnow then stands still,
// and the body actually leaves at uplink speed with nothing moving -- idle,
// as far as ulnow can tell. A draining queue is that progress.
long KernelSendQueueBytes(curl_socket_t socket) {
    if (socket == CURL_SOCKET_BAD) return -1;
    int bytes = 0;
#if defined(__APPLE__)
    socklen_t length = sizeof(bytes);
    if (::getsockopt(socket, SOL_SOCKET, SO_NWRITE, &bytes, &length) != 0) return -1;
#elif defined(__linux__)
    if (::ioctl(socket, SIOCOUTQ, &bytes) != 0) return -1;
#else
    return -1;
#endif
    return bytes;
}

int XferInfoCallback(void* clientp, curl_off_t /*dltotal*/, curl_off_t dlnow, curl_off_t /*ultotal*/,
                      curl_off_t ulnow) {
    auto& state = *static_cast<TransferState*>(clientp);
    try {
        if (state.should_abort != nullptr && *state.should_abort && (*state.should_abort)()) {
            state.cancelled_by_abort = true;
            return 1;
        }
    } catch (...) {
        state.callback_error = std::current_exception();
        return 1;  // nonzero -> CURLE_ABORTED_BY_CALLBACK
    }
    // The first-byte limit stands on its own: a stream with no idle limit
    // still bounds the wait for the server's first byte.
    if (dlnow > 0) state.saw_response_byte = true;
    const bool first_byte = !state.saw_response_byte && state.first_byte_timeout.count() > 0;
    const auto limit = first_byte ? state.first_byte_timeout : state.idle_timeout;
    if (limit.count() <= 0) return 0;
    auto now = std::chrono::steady_clock::now();
    // EITHER direction moving counts as progress. Upload progress was
    // commented out here, which made the entire upload phase of a streaming
    // POST look idle: dlnow stays 0 until the first response byte, so a
    // multi-MB serialized request -- exactly the 512k-1M-token shape this
    // harness exists for -- on an uplink slower than body/idle_timeout was
    // aborted mid-upload, classified Transport (retryable), and failed
    // identically until the retries ran out. The kernel send queue changing
    // is upload progress as well (see KernelSendQueueBytes); a peer that has
    // truly stopped reading leaves it constant, so a stall still times out.
    const long send_queue = KernelSendQueueBytes(state.socket);
    if (dlnow != state.last_dlnow || ulnow != state.last_ulnow ||
        send_queue != state.last_send_queue) {
        state.last_dlnow = dlnow;
        state.last_ulnow = ulnow;
        state.last_send_queue = send_queue;
        state.last_progress = now;
        return 0;
    }
    if (now - state.last_progress > limit) {
        state.first_byte_timed_out = first_byte;
        return 1;  // nonzero -> abort
    }
    return 0;
}

// A body cap as the reader would write it: whole MiB when it is one, else
// bytes.
std::string CapText(std::size_t cap) {
    if (cap % common::kMiB == 0) return std::to_string(cap / common::kMiB) + " MiB";
    return std::to_string(cap) + " bytes";
}

[[noreturn]] void ThrowForCurlCode(CURLcode code, const TransferState& state) {
    // Every cap below is deterministic: the same server sends the same
    // oversized answer again, so they are LocalFailure, not worth a retry.
    if (code == CURLE_WRITE_ERROR && state.headers_exceeded_cap) {
        throw HttpError(HttpErrorKind::LocalFailure,
                        "response headers exceeded 64 KiB; refusing to buffer them");
    }
    if (code == CURLE_WRITE_ERROR && state.body_exceeded_cap) {
        // Name the cap: "failed sending data" would send the reader debugging
        // their own request body instead of a server that never stopped.
        throw HttpError(HttpErrorKind::LocalFailure, "response body exceeded " +
                                                         CapText(state.body_cap) +
                                                         "; refusing to buffer it");
    }
    if (code == CURLE_WRITE_ERROR && state.cancelled_by_sink) {
        throw HttpError(HttpErrorKind::Cancelled, "aborted by sink");
    }
    switch (code) {
        case CURLE_ABORTED_BY_CALLBACK:
            if (state.cancelled_by_abort) throw HttpError(HttpErrorKind::Cancelled, "aborted by caller");
            throw HttpError(HttpErrorKind::Timeout, state.first_byte_timed_out
                                                        ? "no response byte within the first-byte "
                                                          "timeout"
                                                        : "stream idle timeout exceeded");
        case CURLE_FILESIZE_EXCEEDED:
            // MAXFILESIZE_LARGE's abort carried no message of its own: it fell
            // to the generic curl_easy_strerror ("Exceeded the maximum amount
            // of..."), unrecognizable next to Get's named limit error and
            // unclassifiable for retry decisions. Name it -- and name the cap
            // of the ACTUAL mode: Get buffers at 8 MiB, Post/DELETE at 64 MiB
            // (the option below was once set to the Post cap for every mode,
            // so Get's early abort reported the wrong threshold).
            throw HttpError(HttpErrorKind::LocalFailure,
                            "response body exceeded " + CapText(state.body_cap) +
                                " (MAXFILESIZE abort)");
        default:
            // Bounded even if curl ever filled the buffer without its NUL.
            throw HttpErrorForCurlCode(
                code, std::string_view(state.error_buffer,
                                       ::strnlen(state.error_buffer, sizeof(state.error_buffer))));
    }
}

// Where curl's messages delimit a value they cite: ASCII whitespace (never a
// byte of a multi-byte character, whatever the locale), quotes and brackets.
bool IsCitationBoundary(char c) {
    return common::IsAsciiSpace(c) || c == '\'' || c == '"' || c == '(' || c == ')' || c == '<' ||
           c == '>' || c == '[' || c == ']';
}

bool IsAsciiAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool IsSchemeChar(char c) {
    return IsAsciiAlpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

// A URL a message cites: where its scheme begins and where its authority
// does (just past "://").
struct CitedUrl {
    std::size_t scheme;
    std::size_t authority;
};

// Every "scheme://" that begins a URL: the scheme starts the text or follows
// a citation boundary. A "://" inside a query ("?next=http://x") or a
// password does not start one -- it belongs to the URL or credential around it.
std::vector<CitedUrl> CitedUrls(std::string_view text) {
    std::vector<CitedUrl> urls;
    for (std::size_t at = text.find("://"); at != std::string_view::npos;
         at = text.find("://", at + 1)) {
        std::size_t begin = at;
        while (begin > 0 && IsSchemeChar(text[begin - 1])) --begin;
        if (begin == at || !IsAsciiAlpha(text[begin])) continue;
        if (begin > 0 && !IsCitationBoundary(text[begin - 1])) continue;
        urls.push_back({begin, at + 3});
    }
    return urls;
}

// `text` with every credential-shaped span replaced by "***". Conservative by
// design -- an error message losing a path or an e-mail's local part costs
// little, a leaked password a great deal:
//   - a URL's userinfo is everything from its "://" to the LAST '@' before
//     the next cited URL: a password may hold ':', '/', '?', '#', spaces and
//     even a raw '@', so where its authority ends cannot be told from it;
//   - its query, which may carry a key ("?api_key=..."), up to the next
//     boundary;
//   - before the first URL, a scheme-less "user:pass@host" (curl quotes a
//     proxy setting verbatim): back from its last '@' to the opening quote
//     when it is quoted, else to the previous whitespace. (An unquoted one
//     whose password holds a space cannot be told from prose.)
std::string RedactCredentials(std::string_view text) {
    struct Cut {
        std::size_t begin;
        std::size_t end;
    };
    std::vector<Cut> cuts;
    const std::vector<CitedUrl> urls = CitedUrls(text);
    const std::size_t first_url = urls.empty() ? text.size() : urls.front().scheme;

    for (std::size_t from = 0;;) {
        const std::size_t at = text.find('@', from);
        if (at == std::string_view::npos || at >= first_url) break;
        std::size_t begin = 0;
        std::size_t end = first_url;
        const std::size_t quote = text.substr(0, at).find_last_of("'\"");
        const bool quoted =
            quote != std::string_view::npos &&
            std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(quote) + 1,
                       text[quote]) % 2 == 1;
        if (quoted) {
            begin = quote + 1;
            end = std::min(text.find(text[quote], at), first_url);
        } else {
            // Back to whitespace, not to any boundary: a quote or bracket
            // here may be the password's own ("'u:p'w]@h"), never a reason
            // to stop short of the user name.
            for (std::size_t i = at; i > 0; --i) {
                if (common::IsAsciiSpace(text[i - 1])) {
                    begin = i;
                    break;
                }
            }
            if (begin < at && IsCitationBoundary(text[begin])) ++begin;  // its opener stays
            for (std::size_t i = at; i < first_url; ++i) {
                if (common::IsAsciiSpace(text[i])) {
                    end = i;
                    break;
                }
            }
        }
        const std::size_t last_at = text.substr(0, end).rfind('@');
        if (last_at > begin) cuts.push_back({begin, last_at});
        from = std::max(end, last_at + 1);
    }

    for (std::size_t k = 0; k < urls.size(); ++k) {
        const std::size_t after = urls[k].authority;
        const std::size_t bound = k + 1 < urls.size() ? urls[k + 1].scheme : text.size();
        std::size_t host = after;
        const std::size_t at = text.substr(0, bound).rfind('@');
        if (at != std::string_view::npos && at >= after) {
            if (at > after) cuts.push_back({after, at});
            host = at + 1;
        }
        std::size_t url_end = host;
        while (url_end < bound && !IsCitationBoundary(text[url_end])) ++url_end;
        const std::size_t query = text.substr(0, url_end).find('?', host);
        if (query != std::string_view::npos && query + 1 < url_end) {
            cuts.push_back({query + 1, url_end});
        }
    }

    std::string out;
    std::size_t copied = 0;
    for (const Cut& cut : cuts) {
        out.append(text.substr(copied, cut.begin - copied));
        out += "***";
        copied = cut.end;
    }
    out.append(text.substr(copied));
    return out;
}

}  // namespace

std::string SanitizeCurlErrorDetail(std::string_view detail) {
    std::string line = common::ScrubUtf8(RedactCredentials(detail));
    for (char& c : line) {
        // ASCII controls (below space, and DEL) -- not iscntrl, whose answer
        // for bytes past ASCII depends on the locale. One line: no CR/LF, no
        // terminal escapes.
        if (static_cast<unsigned char>(c) < ' ' || c == '\x7f') c = ' ';
    }
    const std::size_t first = line.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    line = line.substr(first, line.find_last_not_of(' ') - first + 1);
    return common::TruncateUtf8Bytes(line, kMaxCurlErrorDetailBytes);
}

// The codes a transfer's own state does not explain. Which side of the
// transient/permanent line a code falls on is the point: TLS and Other used
// to lump both together, so an expired certificate or a CR in a configured
// header was retried for minutes by every caller that retries transport
// failures.
HttpError HttpErrorForCurlCode(int curl_code, std::string_view detail) {
    const auto code = static_cast<CURLcode>(curl_code);
    // curl's account of this transfer when it gave one, else the code's text.
    const std::string sanitized = SanitizeCurlErrorDetail(detail);
    const std::string cause = sanitized.empty() ? curl_easy_strerror(code) : sanitized;
    switch (code) {
        case CURLE_OPERATION_TIMEDOUT:
            return {HttpErrorKind::Timeout, cause};
        case CURLE_COULDNT_CONNECT:
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY:
            return {HttpErrorKind::ConnectFailed, cause};
        case CURLE_SSL_CONNECT_ERROR:
            // A handshake cut short -- a reset, a server mid-restart. A
            // certificate it refused would have said so with one of the codes
            // below.
            return {HttpErrorKind::TlsHandshakeFailed,
                    std::string("TLS handshake failed: ") + cause};
        case CURLE_PEER_FAILED_VERIFICATION:  // == CURLE_SSL_CACERT; also a hostname mismatch
        case CURLE_SSL_CACERT_BADFILE:
        case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_SSL_CRL_BADFILE:
        case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
        case CURLE_SSL_INVALIDCERTSTATUS:
            return {HttpErrorKind::TlsCertificateError,
                    std::string("TLS certificate verification failed: ") + cause};
        case CURLE_SSL_CLIENTCERT:
            // The server asked for a certificate this side did not present:
            // nothing was verified here, but it recurs all the same.
            return {HttpErrorKind::TlsCertificateError,
                    std::string("TLS client certificate refused: ") + cause};
        case CURLE_UNSUPPORTED_PROTOCOL:
        case CURLE_URL_MALFORMAT:
        case CURLE_NOT_BUILT_IN:
        case CURLE_FAILED_INIT:
        case CURLE_OUT_OF_MEMORY:
        case CURLE_BAD_FUNCTION_ARGUMENT:
        case CURLE_UNKNOWN_OPTION:
        case CURLE_SETOPT_OPTION_SYNTAX:
        case CURLE_SSL_ENGINE_NOTFOUND:
        case CURLE_SSL_ENGINE_SETFAILED:
        case CURLE_SSL_ENGINE_INITFAILED:
        case CURLE_SSL_CIPHER:  // a cipher list this build cannot use
            return {HttpErrorKind::LocalFailure, cause};
        case CURLE_SEND_ERROR:
        case CURLE_RECV_ERROR:
        case CURLE_GOT_NOTHING:
        case CURLE_PARTIAL_FILE:
        case CURLE_HTTP2:
        case CURLE_HTTP2_STREAM:
        default:
            // Unlisted codes stay retryable, as everything here once was: a
            // wasted retry is bounded by the caller's policy, while a
            // transient failure misread as permanent fails a whole turn.
            return {HttpErrorKind::TransferFailed, cause};
    }
}

namespace {

// Configures `handle` for one POST transfer, performs it, and returns the
// response. The caller owns the handle's lifetime; everything set here is
// per-transfer, undone by a curl_easy_reset between transfers on a reused
// handle.
HttpResponse ConfigureAndPerform(CURL* handle, const HttpRequest& request, Mode mode,
                                 const HttpHeadersReadySink* on_headers,
                                 const HttpBodyChunkSink* on_chunk) {
    TransferState state;
    state.mode = mode;
    if (mode == Mode::Get) {
        state.body_cap = request.max_response_bytes > 0 ? request.max_response_bytes
                                                        : kMaxResponseBodyBytes;
    } else if (mode == Mode::Blocking && request.max_response_bytes > 0) {
        state.body_cap = request.max_response_bytes;
    }
    state.handle = handle;
    state.on_headers = on_headers;
    state.on_chunk = on_chunk;
    state.idle_timeout = request.idle_timeout;
    state.first_byte_timeout = request.first_byte_timeout;
    state.last_progress = std::chrono::steady_clock::now();
    const ErrorBufferScope error_buffer(handle, state.error_buffer);

    curl_easy_setopt(handle, CURLOPT_URL, request.url.c_str());
    if (mode == Mode::Get) {
        // A GET carries no body; everything else (headers, timeouts, callbacks)
        // is shared with the POST path below.
        curl_easy_setopt(handle, CURLOPT_HTTPGET, 1L);
    } else if (mode == Mode::Delete) {
        // A DELETE may still carry a JSON body (dbgd's session-close takes
        // its on_exit disposition there). CUSTOMREQUEST (not CURLOPT_POST)
        // sends the bare verb; the body rides POSTFIELDS with the correct
        // Content-Length.
        curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "DELETE");
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request.body.data());
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(request.body.size()));
    } else {
        curl_easy_setopt(handle, CURLOPT_POST, 1L);
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request.body.data());
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(request.body.size()));
    }
    // A buffered response may arrive compressed: "" advertises every
    // encoding this libcurl was built to decode and decodes it before
    // WriteCallback, so the body -- and its cap -- are in decoded bytes. A
    // catalog shrinks ~10x (models.dev's 7.5 MB is 0.9 MB as gzip).
    // NOT for Streaming: an SSE stream gains little (each event is a few
    // bytes), and a server compressing one without flushing per event would
    // hold events back until its compressor's block fills -- a latency stall
    // this side could neither see nor undo. Uncompressed, every event leaves
    // the server when it is written.
    if (mode != Mode::Streaming) curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(request.connect_timeout.count()));
    // Early abort when the server states a Content-Length above the cap; the
    // WriteCallback check remains the authority for chunked responses. The
    // threshold is per mode: Get buffers at 8 MiB, Post/DELETE at 64 MiB --
    // setting the Post cap here unconditionally made Get's early abort fire
    // at the wrong threshold (its WriteCallback still caught the real cap).
    // A buffered body may arrive encoded, and Content-Length then counts the
    // ENCODED bytes, which exceed the decoded ones by the codec's framing for
    // an incompressible body: the threshold allows that much, so a body
    // within the decoded cap is never refused by its wire size.
    // Not for Streaming: its sink owns the bytes and OnBody caps none of
    // them, so a stated length past the Post cap is no reason to refuse.
    if (mode != Mode::Streaming) {
        const std::size_t framing = state.body_cap / kEncodedFramingShare + kEncodedFramingFloorBytes;
        const std::size_t early_abort =
            state.body_cap > std::numeric_limits<std::size_t>::max() - framing
                ? std::numeric_limits<std::size_t>::max()
                : state.body_cap + framing;
        curl_easy_setopt(handle, CURLOPT_MAXFILESIZE_LARGE,
                         static_cast<curl_off_t>(std::min<std::size_t>(
                             early_abort,
                             static_cast<std::size_t>(std::numeric_limits<curl_off_t>::max()))));
    }

    // The cap is total, not per-phase, in EVERY mode: a streaming server that
    // accepts the connection and then goes silent must degrade to a bounded
    // error, never wedge the calling thread. Streaming callers that need an
    // unbounded transfer (LLM providers) leave this 0.
    if (request.request_timeout.count() > 0) {
        curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, static_cast<long>(request.request_timeout.count()));
    }

    SListGuard headers_guard;
    for (const auto& header : request.headers) {
        // CR/LF in a header name or value is request smuggling by another
        // name: curl_slist entries are raw "name: value" lines, so an embedded
        // newline would inject an extra request line or header. Headers come
        // from config and provider code -- this is defense in depth, the same
        // screening the response side applies to Set-Cookie/session ids.
        if (header.name.find_first_of("\r\n") != std::string::npos ||
            header.value.find_first_of("\r\n") != std::string::npos) {
            throw HttpError(HttpErrorKind::LocalFailure,
                            "request header '" + header.name + "' contains CR or LF");
        }
        // curl_slist_append returns NULL on allocation failure; assigning it
        // into the guard would free nothing (the old list leaks) and the
        // transfer would run header-less. Named failure instead.
        auto* appended = curl_slist_append(headers_guard.list,
                                           (header.name + ": " + header.value).c_str());
        if (appended == nullptr) {
            throw HttpError(HttpErrorKind::LocalFailure, "out of memory building request headers");
        }
        headers_guard.list = appended;
    }
    // A conditional GET's validators, screened like any header (they are a
    // remote's own header values, stored and sent back).
    if (mode == Mode::Get) {
        const auto add_validator = [&](const char* name, const std::string& value) {
            if (value.empty()) return;
            if (value.find_first_of("\r\n") != std::string::npos) {
                throw HttpError(HttpErrorKind::LocalFailure,
                                std::string("request header '") + name + "' contains CR or LF");
            }
            auto* appended =
                curl_slist_append(headers_guard.list, (std::string(name) + ": " + value).c_str());
            if (appended == nullptr) {
                throw HttpError(HttpErrorKind::LocalFailure,
                                "out of memory building request headers");
            }
            headers_guard.list = appended;
        };
        add_validator("If-None-Match", request.validators.etag);
        add_validator("If-Modified-Since", request.validators.last_modified);
    }
    if (headers_guard.list) curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers_guard.list);

    // Address pinning -- see HttpRequest::pinned_resolves. The list must stay
    // alive for the whole transfer, hence the guard's scope.
    SListGuard resolves_guard;
    for (const auto& entry : request.pinned_resolves) {
        auto* appended = curl_slist_append(resolves_guard.list, entry.c_str());
        if (appended == nullptr) {
            throw HttpError(HttpErrorKind::LocalFailure, "out of memory building resolve entries");
        }
        resolves_guard.list = appended;
    }
    if (resolves_guard.list && !request.proxy.empty()) {
        throw HttpError(HttpErrorKind::LocalFailure,
                        "a pinned request cannot go through a proxy");
    }
    if (resolves_guard.list) {
        curl_easy_setopt(handle, CURLOPT_RESOLVE, resolves_guard.list);
        // A pin is a promise to connect to exactly these addresses. Through
        // a proxy (http_proxy/https_proxy/ALL_PROXY in the environment) the
        // PROXY resolves the host, and the pin is silently void: the empty
        // string disables every proxy, the environment's included.
        curl_easy_setopt(handle, CURLOPT_PROXY, "");
    } else if (!request.proxy.empty()) {
        // The caller chose this route; an empty no-proxy list keeps the
        // environment's no_proxy from sending the request direct instead.
        curl_easy_setopt(handle, CURLOPT_PROXY, request.proxy.c_str());
        curl_easy_setopt(handle, CURLOPT_NOPROXY, "");
    }

    curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, &HeaderCallback);
    curl_easy_setopt(handle, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, &WriteCallback);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &state);

    if (request.should_abort) state.should_abort = &request.should_abort;
    if (request.should_abort ||
        (mode == Mode::Streaming &&
         (request.idle_timeout.count() > 0 || request.first_byte_timeout.count() > 0))) {
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, &XferInfoCallback);
        curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &state);
        // Records the socket the idle check probes for its send queue; see
        // SockOptCallback. Only here, with the progress callback it serves.
        curl_easy_setopt(handle, CURLOPT_SOCKOPTFUNCTION, &SockOptCallback);
        curl_easy_setopt(handle, CURLOPT_SOCKOPTDATA, &state);
    }

    CURLcode code = curl_easy_perform(handle);
    if (state.callback_error) std::rethrow_exception(state.callback_error);
    if (code != CURLE_OK) ThrowForCurlCode(code, state);

    // A RESPONSE WITH NO BODY STILL HAS HEADERS. MaybeFireHeadersReady is
    // reachable only from WriteCallback -- the first body byte -- so a 4xx/5xx
    // with an empty body (or Content-Length: 0) never fired it at all: the
    // provider's is_error_status stayed false, its response_status stayed 0, and
    // StreamComplete fell through to Finalize() and returned an EMPTY ASSISTANT
    // MESSAGE instead of throwing a classified LlmError. A turn that silently
    // produced nothing, for an error the server had already been told about.
    // Idempotent via headers_ready_fired, so the normal path is unaffected.
    MaybeFireHeadersReady(state);

    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    state.response.status = static_cast<int>(status);
    return std::move(state.response);
}

HttpResponse PerformRequest(const HttpRequest& request, Mode mode, const HttpHeadersReadySink* on_headers,
                            const HttpBodyChunkSink* on_chunk) {
    EnsureGlobalInit();
    CurlHandle curl;
    if (!curl.handle) throw HttpError(HttpErrorKind::LocalFailure, "curl_easy_init failed");
    return ConfigureAndPerform(curl.handle, request, mode, on_headers, on_chunk);
}

}  // namespace

std::optional<std::string> FindHeaderCI(const std::vector<HttpHeader>& headers, std::string_view name) {
    for (const auto& header : headers) {
        if (HeaderNameEquals(header.name, name)) return header.value;
    }
    return std::nullopt;
}

HttpValidators HttpResponse::validators() const {
    HttpValidators out;
    if (const auto etag = FindHeaderCI(headers, "ETag")) out.etag = *etag;
    if (const auto modified = FindHeaderCI(headers, "Last-Modified")) out.last_modified = *modified;
    return out;
}

HttpResponse HttpClient::Post(const HttpRequest& request) const {
    return PerformRequest(request, Mode::Blocking, nullptr, nullptr);
}

// Model catalogs (track N) list via GET <url>/models; the request body is
// ignored. request_timeout is honored exactly as for Post() -- the catalog
// implementation sets a bounded one, since a hung backend must not wedge the
// caller (a session worker or the command pool) for the chat-length timeout.
HttpResponse HttpClient::Get(const HttpRequest& request) const {
    return PerformRequest(request, Mode::Get, nullptr, nullptr);
}

HttpResponse HttpClient::StreamGet(const HttpRequest& request, const HttpBodyChunkSink& on_chunk) const {
    return PerformRequest(request, Mode::Get, nullptr, &on_chunk);
}

// DELETE with no body, for method-exact remote routes (the windbg tool's
// dbgd session-close). Same timeout semantics as Post()/Get().
HttpResponse HttpClient::Delete(const HttpRequest& request) const {
    return PerformRequest(request, Mode::Delete, nullptr, nullptr);
}

HttpResponse HttpClient::StreamPost(const HttpRequest& request, const HttpHeadersReadySink& on_headers,
                                     const HttpBodyChunkSink& on_chunk) const {
    return PerformRequest(request, Mode::Streaming, &on_headers, &on_chunk);
}

// --- HttpSession -------------------------------------------------------------

namespace {

CURL* AsCurl(void* handle) { return static_cast<CURL*>(handle); }

}  // namespace

HttpSession::HttpSession() {
    EnsureGlobalInit();
    handle_ = curl_easy_init();
    if (handle_ == nullptr) throw HttpError(HttpErrorKind::LocalFailure, "curl_easy_init failed");
}

HttpSession::~HttpSession() {
    if (handle_ != nullptr) curl_easy_cleanup(AsCurl(handle_));
}

namespace {

// The reset must run after EVERY transfer -- success, transport failure, or
// sink abort: options are per-transfer (a request_timeout set once would leak
// into an unbounded later transfer), while the connection cache survives the
// reset. That asymmetry is the whole reason HttpSession works.
struct ResetOnScopeExit {
    CURL* handle;
    ~ResetOnScopeExit() { curl_easy_reset(handle); }
};

// The reset does not clear the handle's DNS cache, and a CURLOPT_RESOLVE pin
// lives there: it would steer a later, unpinned transfer to the same
// host:port. Pinning callers use HttpClient's per-call handles.
void RefusePins(const HttpRequest& request) {
    if (!request.pinned_resolves.empty()) {
        throw HttpError(HttpErrorKind::LocalFailure,
                        "a reused HTTP session cannot pin addresses");
    }
}

}  // namespace

HttpResponse HttpSession::Post(const HttpRequest& request) const {
    RefusePins(request);
    CURL* curl = AsCurl(handle_);
    ResetOnScopeExit reset{curl};
    return ConfigureAndPerform(curl, request, Mode::Blocking, nullptr, nullptr);
}

HttpResponse HttpSession::StreamPost(const HttpRequest& request, const HttpHeadersReadySink& on_headers,
                                     const HttpBodyChunkSink& on_chunk) const {
    RefusePins(request);
    CURL* curl = AsCurl(handle_);
    ResetOnScopeExit reset{curl};
    return ConfigureAndPerform(curl, request, Mode::Streaming, &on_headers, &on_chunk);
}

}  // namespace minimal::net
