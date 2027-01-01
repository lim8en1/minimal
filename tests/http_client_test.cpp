#include <catch2/catch_test_macros.hpp>

#include "minimal/net/http_client.hpp"
#include "minimal/net/curl_error.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <zlib.h>

#ifdef MINIMAL_TEST_HAVE_OPENSSL
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
// The server's key generation (EVP_EC_gen) is 3.0 API; CMake asks for 3.0,
// and this holds the line should the headers found disagree.
#if OPENSSL_VERSION_MAJOR < 3
#undef MINIMAL_TEST_HAVE_OPENSSL
#endif
#endif

#include "minimal/net/policy.hpp"
#include "minimal/common/units.hpp"
#include "minimal/testing/env_guard.hpp"
#include "loopback_http_server.hpp"

using namespace minimal::net;

namespace {

// One-shot loopback HTTP server for the transport tests: binds an ephemeral
// port on 127.0.0.1, serves `responses` (one per accepted connection, in
// order) from a background thread, and stops when the listen socket closes.
class LoopbackServer {
public:
    explicit LoopbackServer(std::vector<std::string> responses) : responses_(std::move(responses)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;  // ephemeral
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 1) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }

    ~LoopbackServer() {
        if (listen_fd_ >= 0) {
            // shutdown() first: on Linux, close() alone does not wake a thread
            // blocked in accept(), and the join below would hang forever.
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) thread_.join();
    }

    int port() const { return port_; }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/v1/models"; }

private:
    static void SendAll(int fd, const std::string& bytes) {
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        std::size_t sent = 0;
        while (sent < bytes.size()) {
#ifdef MSG_NOSIGNAL
            ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
#else
            ssize_t n = ::write(fd, bytes.data() + sent, bytes.size() - sent);
#endif
            if (n <= 0) return;  // client went away (e.g. body-cap abort) -- stop serving
            sent += static_cast<std::size_t>(n);
        }
    }

    void Serve() {
        // Bound the accept wait so a test that never connects cannot hang the
        // suite: the thread exits after the timeout with the socket unbound.
        timeval tv{5, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (const auto& response : responses_) {
            int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) return;  // listen closed or timed out
            // Drain the request head (method/headers) before answering; the
            // tests make no assertions about it, it just must not confuse the
            // response framing.
            std::string request;
            char buffer[4096];
            while (request.find("\r\n\r\n") == std::string::npos) {
                ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                request.append(buffer, static_cast<std::size_t>(n));
            }
            SendAll(fd, response);
            ::close(fd);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::vector<std::string> responses_;
    std::thread thread_;
};

std::string SimpleResponse(std::string_view body) {
    return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + std::string(body);
}

}  // namespace

TEST_CASE("FindHeaderCI matches regardless of case", "[http_client]") {
    std::vector<HttpHeader> headers{{"Content-Type", "application/json"}, {"Retry-After", "30"}};

    CHECK(FindHeaderCI(headers, "content-type") == "application/json");
    CHECK(FindHeaderCI(headers, "CONTENT-TYPE") == "application/json");
    CHECK(FindHeaderCI(headers, "retry-after") == "30");
}

TEST_CASE("FindHeaderCI returns nullopt when absent", "[http_client]") {
    std::vector<HttpHeader> headers{{"Content-Type", "application/json"}};
    CHECK_FALSE(FindHeaderCI(headers, "Authorization").has_value());
    CHECK_FALSE(FindHeaderCI({}, "Content-Type").has_value());
}

TEST_CASE("Get exercises the request path and classifies connect failures", "[http_client]") {
    HttpClient http;
    HttpRequest request;
    request.url = "http://127.0.0.1:1/models";  // port 1: nothing listens
    request.connect_timeout = std::chrono::milliseconds(500);

    try {
        (void)http.Get(request);
        FAIL("expected a transport error");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::ConnectFailed);
    }
}

TEST_CASE("Get round-trips status, headers and body over a real loopback connection",
          "[http_client]") {
    // This is the test that pins the GET transport: Mode::Get originally fell
    // into the streaming branch of WriteCallback and silently dropped every
    // response body, which the canned-body catalog tests could never see.
    LoopbackServer server({SimpleResponse(R"({"data":[{"id":"local-model"}]})")});
    HttpClient http;
    HttpRequest request;
    request.url = server.url();
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(2000);

    HttpResponse response = http.Get(request);
    CHECK(response.status == 200);
    CHECK(response.body == R"({"data":[{"id":"local-model"}]})");
    CHECK(FindHeaderCI(response.headers, "Content-Type") == "application/json");
}

TEST_CASE("a pinned request connects to its pin, not through an environment proxy",
          "[http_client]") {
    // Regression: libcurl honours http_proxy for a pinned request too, and
    // the proxy resolves the host itself -- the rebinding window the pin
    // closes. Port 1 on loopback refuses: through it, the GET fails.
    LoopbackServer server({SimpleResponse("pinned")});
    // Set for this test only; a no_proxy from the caller's environment,
    // which could exempt the host and pass the test unfixed, is cleared.
    const minimal::testing::ProxyEnv clean;
    const minimal::testing::ScopedEnv proxy("http_proxy", "http://127.0.0.1:1");
    HttpClient http;
    HttpRequest request;
    request.url = "http://pinned.invalid:" + std::to_string(server.port()) + "/";
    request.pinned_resolves = {"pinned.invalid:" + std::to_string(server.port()) + ":127.0.0.1"};
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(2000);
    std::optional<HttpResponse> response;
    std::string failure;
    try {
        response = http.Get(request);
    } catch (const HttpError& error) {
        failure = error.what();
    }
    INFO(failure);
    REQUIRE(response.has_value());
    CHECK(response->body == "pinned");
}

TEST_CASE("a request naming a proxy goes through it, whatever no_proxy says",
          "[http_client][proxy]") {
    // The caller decided the route: no_proxy naming the host must not send
    // the request direct (here, to a name that does not resolve at all).
    minimal::test::LoopbackHttpServer proxy_server(
        {minimal::test::HttpResponseOf(200, "OK", "text/plain", "proxied")});
    const minimal::testing::ProxyEnv clean;
    const minimal::testing::ScopedEnv no_proxy("no_proxy", "far.invalid");
    HttpClient http;
    HttpRequest request;
    request.url = "http://far.invalid/page";
    request.proxy = proxy_server.url("");
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(2000);
    const auto response = http.Get(request);
    CHECK(response.body == "proxied");
    const auto heads = proxy_server.requests();
    REQUIRE(heads.size() == 1);
    // An HTTP proxy is sent the absolute URL.
    CHECK(heads[0].starts_with("GET http://far.invalid/page "));
}

TEST_CASE("a pinned request naming a proxy is refused unsent", "[http_client][proxy]") {
    HttpClient http;
    HttpRequest request;
    request.url = "http://pinned.invalid:1/";
    request.pinned_resolves = {"pinned.invalid:1:127.0.0.1"};
    request.proxy = "http://127.0.0.1:1";
    try {
        (void)http.Get(request);
        FAIL("expected HttpError");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::LocalFailure);
    }
}

TEST_CASE("EnvironmentProxyFor follows libcurl's environment rules", "[http_client][proxy]") {
    const minimal::testing::ProxyEnv clean;
    CHECK(EnvironmentProxyFor("https", "example.com").empty());

    SECTION("the scheme's own variable, never HTTP_PROXY") {
        const minimal::testing::ScopedEnv upper("HTTP_PROXY", "http://upper:1");
        CHECK(EnvironmentProxyFor("http", "example.com").empty());
        const minimal::testing::ScopedEnv lower("http_proxy", "http://lower:1");
        CHECK(EnvironmentProxyFor("http", "example.com") == "http://lower:1");
        CHECK(EnvironmentProxyFor("https", "example.com").empty());
        const minimal::testing::ScopedEnv https_upper("HTTPS_PROXY", "http://secure:1");
        CHECK(EnvironmentProxyFor("https", "example.com") == "http://secure:1");
    }
    SECTION("all_proxy is the fallback, and a set but empty variable means none") {
        const minimal::testing::ScopedEnv all("ALL_PROXY", "http://all:1");
        CHECK(EnvironmentProxyFor("https", "example.com") == "http://all:1");
        const minimal::testing::ScopedEnv empty("https_proxy", "");
        CHECK(EnvironmentProxyFor("https", "example.com").empty());
    }
    SECTION("no_proxy: a domain with its subdomains, an address or range, or *") {
        const minimal::testing::ScopedEnv proxy("https_proxy", "http://proxy:1");
        const minimal::testing::ScopedEnv no_proxy("NO_PROXY",
                                                " .Corp.example, 10.0.0.0/8 ::1,192.0.2.7");
        CHECK(EnvironmentProxyFor("https", "corp.example").empty());
        CHECK(EnvironmentProxyFor("https", "git.corp.example").empty());
        CHECK(EnvironmentProxyFor("https", "git.corp.example.").empty());
        CHECK(EnvironmentProxyFor("https", "notcorp.example") == "http://proxy:1");
        CHECK(EnvironmentProxyFor("https", "10.200.0.1").empty());
        CHECK(EnvironmentProxyFor("https", "11.0.0.1") == "http://proxy:1");
        CHECK(EnvironmentProxyFor("https", "::1").empty());
        CHECK(EnvironmentProxyFor("https", "192.0.2.7").empty());
        CHECK(EnvironmentProxyFor("https", "192.0.2.8") == "http://proxy:1");
        // The lowercase variable wins over the uppercase one.
        const minimal::testing::ScopedEnv lower("no_proxy", "*");
        CHECK(EnvironmentProxyFor("https", "anything.example").empty());
    }
}

TEST_CASE("Post buffers the body over a real loopback connection", "[http_client]") {
    LoopbackServer server({SimpleResponse(R"({"ok":true})")});
    HttpClient http;
    HttpRequest request;
    request.url = server.url();
    request.body = R"({"messages":[]})";
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(2000);

    HttpResponse response = http.Post(request);
    CHECK(response.status == 200);
    CHECK(response.body == R"({"ok":true})");
}

TEST_CASE("a buffered response past the size cap aborts with an error", "[http_client]") {
    // Past the 8 MiB cap and its allowance for an encoded body's framing;
    // the server's write fails mid-body when the client aborts, which
    // SendAll handles by stopping.
    std::string body(kMaxResponseBodyBytes + kMaxResponseBodyBytes / kEncodedFramingShare +
                         kEncodedFramingFloorBytes + 1,
                     'x');
    LoopbackServer server({SimpleResponse(body)});
    HttpClient http;
    HttpRequest request;
    request.url = server.url();
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(10000);

    try {
        (void)http.Get(request);
        FAIL("expected the body cap to abort the transfer");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::LocalFailure);
        // The server states the Content-Length, so Get's EARLY abort
        // (CURLOPT_MAXFILESIZE_LARGE at its own 8 MiB threshold plus the
        // encoded-framing allowance, per mode since the wrong-threshold fix)
        // fires before any body byte arrives -- the WriteCallback's "...;
        // refusing to buffer it" is the chunked-response path.
        CHECK(std::string(error.what()).find("response body exceeded 8 MiB") !=
              std::string::npos);
    }
}

TEST_CASE("a GET names its own body cap, above or below the default", "[http_client]") {
    HttpClient http;
    HttpRequest request;
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(30000);
    {
        // Below: the request's bound is the one enforced, and named.
        LoopbackServer server({SimpleResponse(std::string(2000, 'x'))});
        request.url = server.url();
        request.max_response_bytes = 1000;
        try {
            (void)http.Get(request);
            FAIL("expected the request's cap to abort the transfer");
        } catch (const HttpError& error) {
            CHECK(error.kind() == HttpErrorKind::LocalFailure);
            CHECK(std::string(error.what()).find("1000 bytes") != std::string::npos);
        }
    }
    {
        // Above: a document past the default cap arrives whole.
        const std::string body(kMaxResponseBodyBytes + 1, 'x');
        LoopbackServer server({SimpleResponse(body)});
        request.url = server.url();
        request.max_response_bytes = 2 * kMaxResponseBodyBytes;
        const HttpResponse response = http.Get(request);
        CHECK(response.status == 200);
        CHECK(response.body.size() == body.size());
    }
}

TEST_CASE("a connection closed without a reply is a transient TransferFailed", "[http_client]") {
    // An empty "response": the server reads the request and hangs up --
    // CURLE_GOT_NOTHING, what a backend restarting under the request looks
    // like. Retrying can help, so it must not land in LocalFailure.
    LoopbackServer server({""});
    HttpClient http;
    HttpRequest request;
    request.url = server.url();
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(10000);

    try {
        (void)http.Post(request);
        FAIL("expected a transport error");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::TransferFailed);
    }
}

TEST_CASE("a CR or LF in a request header is a LocalFailure, refused before sending",
          "[http_client]") {
    HttpClient http;
    HttpRequest request;
    request.url = "http://127.0.0.1:1/models";  // never contacted
    request.headers.push_back({"X-Tenant", "a\r\nInjected: yes"});

    try {
        (void)http.Post(request);
        FAIL("expected the header to be refused");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::LocalFailure);
        CHECK(std::string(error.what()).find("contains CR or LF") != std::string::npos);
    }
}

TEST_CASE("HttpErrorForCurlCode splits curl failures by whether a retry can help",
          "[http_client]") {
    // Each code's kind is what a caller's retry decision reads: TLS and the
    // old catch-all Other used to mix transient and permanent causes.
    const auto kind = [](CURLcode code) { return HttpErrorForCurlCode(code).kind(); };

    CHECK(kind(CURLE_COULDNT_CONNECT) == HttpErrorKind::ConnectFailed);
    CHECK(kind(CURLE_COULDNT_RESOLVE_HOST) == HttpErrorKind::ConnectFailed);
    CHECK(kind(CURLE_COULDNT_RESOLVE_PROXY) == HttpErrorKind::ConnectFailed);
    CHECK(kind(CURLE_OPERATION_TIMEDOUT) == HttpErrorKind::Timeout);

    CHECK(kind(CURLE_SSL_CONNECT_ERROR) == HttpErrorKind::TlsHandshakeFailed);
    for (const CURLcode code :
         {CURLE_PEER_FAILED_VERIFICATION, CURLE_SSL_CACERT_BADFILE, CURLE_SSL_CERTPROBLEM,
          CURLE_SSL_ISSUER_ERROR, CURLE_SSL_CRL_BADFILE, CURLE_SSL_PINNEDPUBKEYNOTMATCH,
          CURLE_SSL_INVALIDCERTSTATUS, CURLE_SSL_CLIENTCERT}) {
        INFO("curl code " << code);
        CHECK(kind(code) == HttpErrorKind::TlsCertificateError);
    }

    for (const CURLcode code : {CURLE_SEND_ERROR, CURLE_RECV_ERROR, CURLE_GOT_NOTHING,
                                CURLE_PARTIAL_FILE, CURLE_HTTP2, CURLE_HTTP2_STREAM}) {
        INFO("curl code " << code);
        CHECK(kind(code) == HttpErrorKind::TransferFailed);
    }
    // An unlisted code stays retryable, as every unnamed failure was before.
    CHECK(kind(CURLE_WEIRD_SERVER_REPLY) == HttpErrorKind::TransferFailed);

    for (const CURLcode code : {CURLE_UNSUPPORTED_PROTOCOL, CURLE_URL_MALFORMAT, CURLE_NOT_BUILT_IN,
                                CURLE_FAILED_INIT, CURLE_OUT_OF_MEMORY, CURLE_BAD_FUNCTION_ARGUMENT,
                                CURLE_UNKNOWN_OPTION, CURLE_SETOPT_OPTION_SYNTAX,
                                CURLE_SSL_ENGINE_NOTFOUND, CURLE_SSL_ENGINE_SETFAILED,
                                CURLE_SSL_ENGINE_INITFAILED, CURLE_SSL_CIPHER}) {
        INFO("curl code " << code);
        CHECK(kind(code) == HttpErrorKind::LocalFailure);
    }
}

TEST_CASE("HttpErrorForCurlCode names the TLS failure in its message", "[http_client]") {
    CHECK(std::string(HttpErrorForCurlCode(CURLE_PEER_FAILED_VERIFICATION).what())
              .rfind("TLS certificate verification failed: ", 0) == 0);
    CHECK(std::string(HttpErrorForCurlCode(CURLE_SSL_CONNECT_ERROR).what())
              .rfind("TLS handshake failed: ", 0) == 0);
    // Not "verification failed": the server wanted a certificate we lack.
    CHECK(std::string(HttpErrorForCurlCode(CURLE_SSL_CLIENTCERT).what())
              .rfind("TLS client certificate refused: ", 0) == 0);
}

TEST_CASE("HttpErrorForCurlCode says what curl's error buffer says, after the kind's prefix",
          "[http_client]") {
    // curl_easy_strerror names the code ("SSL peer certificate or SSH remote
    // key was not OK"); the transfer's error buffer names the cause.
    CHECK(std::string(HttpErrorForCurlCode(CURLE_PEER_FAILED_VERIFICATION,
                                           "SSL certificate problem: certificate has expired")
                          .what()) ==
          "TLS certificate verification failed: SSL certificate problem: certificate has expired");
    CHECK(std::string(HttpErrorForCurlCode(CURLE_SSL_CONNECT_ERROR, "wrong version number").what()) ==
          "TLS handshake failed: wrong version number");
    // A kind without a prefix: the detail is the message.
    const HttpError connect = HttpErrorForCurlCode(
        CURLE_COULDNT_CONNECT,
        "Failed to connect to 127.0.0.1 port 1 after 0 ms: Couldn't connect to server");
    CHECK(connect.kind() == HttpErrorKind::ConnectFailed);
    CHECK(std::string(connect.what()) ==
          "Failed to connect to 127.0.0.1 port 1 after 0 ms: Couldn't connect to server");

    // No detail, or only blanks: curl's text for the code.
    for (const std::string_view detail : {std::string_view(), std::string_view(" \n\t ")}) {
        CHECK(std::string(HttpErrorForCurlCode(CURLE_PEER_FAILED_VERIFICATION, detail).what()) ==
              std::string("TLS certificate verification failed: ") +
                  curl_easy_strerror(CURLE_PEER_FAILED_VERIFICATION));
    }
}

TEST_CASE("SanitizeCurlErrorDetail keeps a message one bounded line", "[http_client]") {
    // One line: a CR/LF would split a log record or a status line.
    CHECK(SanitizeCurlErrorDetail("SSL certificate problem:\r\ncertificate has expired\n") ==
          "SSL certificate problem:  certificate has expired");
    // Ill-formed UTF-8 is scrubbed, not passed on.
    CHECK(SanitizeCurlErrorDetail("bad \xC3 byte") == "bad \xEF\xBF\xBD byte");

    // Bounded, and never cut through a character -- whatever the cap's
    // parity: the prefix puts an é's lead byte exactly at the last kept byte.
    CHECK(SanitizeCurlErrorDetail(std::string(4 * kMaxCurlErrorDetailBytes, 'x')).size() ==
          kMaxCurlErrorDetailBytes);
    std::string wide(kMaxCurlErrorDetailBytes - 1, 'a');
    for (std::size_t i = 0; i < kMaxCurlErrorDetailBytes; ++i) wide += "\xC3\xA9";  // é
    const std::string cut = SanitizeCurlErrorDetail(wide);
    CHECK(cut == std::string(kMaxCurlErrorDetailBytes - 1, 'a'));  // the straddling é dropped whole
}

TEST_CASE("SanitizeCurlErrorDetail redacts credentials whatever the password holds",
          "[http_client][invariant]") {
    // A password may hold anything a URL's userinfo can, escaped or not: a
    // credential leaking into a log is the failure that matters, so every
    // case below must lose "s3cret" entirely.
    const char* const passwords[] = {"s3cret",      "s3:cret",   "s3/cret",  "s3?cret",
                                     "s3#cret",     "s3%40cret", "s3 cret",  "s3@cret",
                                     "pa(s3cret)s", "s3,cret",   "s3'cret]", "s3://cret"};
    for (const char* password : passwords) {
        const std::string url = std::string("http://alice:") + password + "@proxy:3128/x";
        for (const std::string& message :
             {"Unsupported proxy scheme for '" + url + "'", "Failed to reach " + url,
              "Could not use \"" + url + "\" (proxy)"}) {
            const std::string sanitized = SanitizeCurlErrorDetail(message);
            INFO(message << " -> " << sanitized);
            CHECK(sanitized.find("cret") == std::string::npos);
            CHECK(sanitized.find("alice") == std::string::npos);
            CHECK(sanitized.find("@proxy:3128") != std::string::npos);  // the host stays
        }
        // Scheme-less, as a proxy setting is quoted.
        const std::string bare =
            std::string("Unsupported proxy syntax in 'alice:") + password + "@proxy:3128'";
        INFO(bare << " -> " << SanitizeCurlErrorDetail(bare));
        CHECK(SanitizeCurlErrorDetail(bare) == "Unsupported proxy syntax in '***@proxy:3128'");
    }

    CHECK(SanitizeCurlErrorDetail("Unsupported proxy scheme for 'socks9://alice:s3cret@proxy:1080'") ==
          "Unsupported proxy scheme for 'socks9://***@proxy:1080'");
    // Two URLs: each loses its own userinfo, the text between them stays.
    CHECK(SanitizeCurlErrorDetail("see http://u@host/x and https://u:p@h:8443/a") ==
          "see http://***@host/x and https://***@h:8443/a");
    // A query may carry a key.
    CHECK(SanitizeCurlErrorDetail("GET https://api.example/search?key=SECRET failed") ==
          "GET https://api.example/search?*** failed");
    // A "://" inside a query does not start a URL that hides the userinfo.
    CHECK(SanitizeCurlErrorDetail("in 'alice:s3cret@proxy/p?next=http://x/y'") ==
          "in '***@proxy/p?next=http://x/y'");
    // No '@', no query: untouched.
    CHECK(SanitizeCurlErrorDetail("Failed to connect to 127.0.0.1:1 after 0 ms") ==
          "Failed to connect to 127.0.0.1:1 after 0 ms");
}

namespace {

// A loopback port nothing listens on: bound (so no one else takes it while
// it is read), then closed. A connection to it is refused at once.
int UnusedLoopbackPort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    const bool bound = ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                       ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    ::close(fd);
    REQUIRE(bound);
    return ntohs(address.sin_port);
}

}  // namespace

TEST_CASE("a refused connection's message comes from curl's error buffer", "[http_client]") {
    // Both handle paths: a one-shot HttpClient and a reused HttpSession,
    // whose handle outlives the transfer that owned the buffer -- so each of
    // its failures must report its own target, not the previous one's.
    const auto request_to = [](int port) {
        HttpRequest request;
        request.url = "http://127.0.0.1:" + std::to_string(port) + "/models";
        request.connect_timeout = std::chrono::milliseconds(500);
        return request;
    };
    const auto port_named = [](const std::string& message, int port) {
        return message.find("127.0.0.1:" + std::to_string(port)) != std::string::npos ||
               message.find("port " + std::to_string(port)) != std::string::npos;
    };
    const std::string generic = curl_easy_strerror(CURLE_COULDNT_CONNECT);

    const int first = UnusedLoopbackPort();
    try {
        (void)HttpClient{}.Get(request_to(first));
        FAIL("expected a transport error");
    } catch (const HttpError& error) {
        INFO(error.what());
        CHECK(error.kind() == HttpErrorKind::ConnectFailed);
        CHECK(std::string(error.what()) != generic);
        CHECK(port_named(error.what(), first));
    }

    HttpSession session;
    for (const int port : {first, UnusedLoopbackPort()}) {
        try {
            (void)session.Post(request_to(port));
            FAIL("expected a transport error");
        } catch (const HttpError& error) {
            INFO(error.what());
            CHECK(error.kind() == HttpErrorKind::ConnectFailed);
            CHECK(port_named(error.what(), port));
        }
    }
    // And the reused handle still serves a good transfer after them.
    LoopbackServer server({SimpleResponse(R"({"ok":true})")});
    HttpRequest good;
    good.url = server.url();
    good.connect_timeout = std::chrono::milliseconds(2000);
    good.request_timeout = std::chrono::milliseconds(2000);
    CHECK(session.Post(good).status == 200);
}

TEST_CASE("a reused session refuses a pinned request, unsent", "[http_client]") {
    // Its reset keeps the DNS cache a pin lives in, so the pin would steer a
    // later unpinned transfer to the same host:port.
    HttpRequest request;
    request.url = "http://pinned.invalid:" + std::to_string(UnusedLoopbackPort()) + "/";
    request.pinned_resolves = {"pinned.invalid:80:127.0.0.1"};
    HttpSession session;
    for (const bool streaming : {false, true}) {
        CAPTURE(streaming);
        try {
            if (streaming) {
                (void)session.StreamPost(
                    request, [](int, const std::vector<HttpHeader>&) {},
                    [](std::string_view) { return true; });
            } else {
                (void)session.Post(request);
            }
            FAIL("expected the pin to be refused");
        } catch (const HttpError& error) {
            CHECK(error.kind() == HttpErrorKind::LocalFailure);
            CHECK(std::string(error.what()).find("cannot pin") != std::string::npos);
        }
    }
}

#ifdef MINIMAL_TEST_HAVE_OPENSSL

namespace {

struct FdCloser {
    void operator()(const int* fd) const {
        if (*fd >= 0) ::close(*fd);
        delete fd;
    }
};
using OwnedFd = std::unique_ptr<int, FdCloser>;

// A loopback TLS server presenting a freshly generated self-signed
// certificate to one connection. Nothing trusts it, so a client verifying
// the peer fails the handshake -- what an untrusted backend certificate
// looks like on the wire. Every resource is owned, so a REQUIRE failing
// halfway through the constructor leaks nothing.
class SelfSignedTlsServer {
public:
    SelfSignedTlsServer() {
        key_.reset(EVP_EC_gen("P-256"));
        REQUIRE(key_ != nullptr);
        cert_.reset(X509_new());
        REQUIRE(cert_ != nullptr);
        X509* cert = cert_.get();
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        constexpr long kDaySeconds = 24L * 60 * 60;
        X509_gmtime_adj(X509_getm_notBefore(cert), -kDaySeconds);
        X509_gmtime_adj(X509_getm_notAfter(cert), kDaySeconds);
        X509_NAME* name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("127.0.0.1"), -1, -1, 0);
        X509_set_issuer_name(cert, name);
        X509_set_pubkey(cert, key_.get());
        REQUIRE(X509_sign(cert, key_.get(), EVP_sha256()) > 0);
        ctx_.reset(SSL_CTX_new(TLS_server_method()));
        REQUIRE(ctx_ != nullptr);
        REQUIRE(SSL_CTX_use_certificate(ctx_.get(), cert) == 1);
        REQUIRE(SSL_CTX_use_PrivateKey(ctx_.get(), key_.get()) == 1);

        listen_fd_.reset(new int(::socket(AF_INET, SOCK_STREAM, 0)));
        REQUIRE(*listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(*listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(*listen_fd_, 1) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(*listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }

    // Wakes the worker and joins it BEFORE the descriptor closes: closed
    // first, its number could be reused under the worker's accept().
    ~SelfSignedTlsServer() {
        ::shutdown(*listen_fd_, SHUT_RDWR);
        if (thread_.joinable()) thread_.join();
    }

    std::string url() const { return "https://127.0.0.1:" + std::to_string(port_) + "/v1/models"; }

private:
    void Serve() {
        // poll() bounds the wait for a client on every platform (SO_RCVTIMEO
        // does not bound accept() on Linux); the destructor's shutdown()
        // wakes it early.
        constexpr int kWaitMs = 5000;
        pollfd waiting{*listen_fd_, POLLIN, 0};
        if (::poll(&waiting, 1, kWaitMs) <= 0) return;
        const OwnedFd fd(new int(::accept(*listen_fd_, nullptr, nullptr)));
        if (*fd < 0) return;
        timeval tv{5, 0};  // and the handshake, should the client stall in it
        (void)::setsockopt(*fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(*fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        const std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(ctx_.get()), &SSL_free);
        if (ssl == nullptr || SSL_set_fd(ssl.get(), *fd) != 1) return;
        (void)SSL_accept(ssl.get());  // the client refuses the certificate mid-handshake
    }

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key_{nullptr, &EVP_PKEY_free};
    std::unique_ptr<X509, decltype(&X509_free)> cert_{nullptr, &X509_free};
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx_{nullptr, &SSL_CTX_free};
    OwnedFd listen_fd_{new int(-1)};
    int port_ = 0;
    std::thread thread_;
};

}  // namespace

TEST_CASE("an untrusted certificate is named by its cause, not curl's generic text",
          "[http_client][tls]") {
    SelfSignedTlsServer server;
    HttpRequest request;
    request.url = server.url();
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(5000);

    try {
        (void)HttpClient{}.Get(request);
        FAIL("expected the certificate to be refused");
    } catch (const HttpError& error) {
        const std::string message = error.what();
        INFO(message);
        CHECK(error.kind() == HttpErrorKind::TlsCertificateError);
        // What every backend reports: the prefix, then a cause of its own
        // rather than the code's generic text, on one line.
        const std::string prefix = "TLS certificate verification failed: ";
        CHECK(message.rfind(prefix, 0) == 0);
        CHECK(message.size() > prefix.size());
        CHECK(message != prefix + curl_easy_strerror(CURLE_PEER_FAILED_VERIFICATION));
        CHECK(message.find('\n') == std::string::npos);
#if !defined(__APPLE__)
        // OpenSSL's own wording -- "self-signed" (3.x). Not asserted on Apple
        // builds: curl there may verify through Security.framework, whose
        // wording is its own.
        CHECK(message.find("self") != std::string::npos);
#endif
    }
}

#endif  // MINIMAL_TEST_HAVE_OPENSSL

namespace {

// A loopback server that consumes the request body SLOWLY but STEADILY -- the
// wire shape of a modest uplink. It reads 32 KiB per 30 ms slice, so a 2 MiB
// upload takes ~2 s of continuously-advancing upload progress with zero
// response bytes until the end.
class SlowReadServer {
public:
    SlowReadServer() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 1) == 0);
        // On loopback the kernel buffers absorb a small body instantly, which
        // would make curl finish "uploading" before the drain even starts --
        // and the post-upload silence would then be a LEGITIMATE idle abort. A
        // tiny receive window keeps curl actively writing for the whole drain,
        // which is what "slow uplink" actually looks like.
        int rcvbuf = 16 * 1024;
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { Serve(); });
    }
    ~SlowReadServer() {
        if (listen_fd_ >= 0) {
            // shutdown() first: on Linux, close() alone does not wake a thread
            // blocked in accept(), and the join below would hang forever.
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) thread_.join();
    }
    int port() const { return port_; }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/v1/chat"; }

private:
    void Serve() {
        timeval tv{10, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) return;
        std::string request;
        char buffer[32 * 1024];
        // Headers first; Content-Length is how the server knows when the body
        // is done (the client then waits for the response, so a server that
        // kept recv-ing would deadlock the shape this test exists to prove).
        std::size_t content_length = 0;
        while (request.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                ::close(fd);
                return;
            }
            request.append(buffer, static_cast<std::size_t>(n));
        }
        if (const auto marker = request.find("Content-Length: "); marker != std::string::npos) {
            content_length = std::strtoull(request.c_str() + marker + 15, nullptr, 10);
        }
        const auto body_start = request.find("\r\n\r\n") + 4;
        std::size_t received = request.size() - body_start;
        // The body, in slices -- each slice is upload progress the transfer
        // callback must count, even though dlnow stays 0 the whole time.
        while (received < content_length) {
            ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            received += static_cast<std::size_t>(n);
            // 60 ms, not 30: the drain must stay ABOVE the idle timeout for
            // the old code (progress never moved anything) to still fail,
            // and the margin below assumes a loaded 8-way ctest can stall
            // the client thread between progress callbacks. 60 ms slices
            // stretch the drain past the widened 3 s idle without letting
            // any single legitimate slice gap approach it.
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }
        const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        (void)!::send(fd, response.data(), response.size(), 0);
        ::close(fd);
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::thread thread_;
};

}  // namespace

TEST_CASE("upload progress counts toward the streaming idle timeout", "[http_client][invariant]") {
    // The idle callback used to watch DOWNLOADS only. During the entire upload
    // phase of a streaming POST, dlnow == 0 -- so a multi-MB serialized request
    // (the 512k-1M-token shape) on a modest uplink was killed at the idle
    // timeout as "stalled", classified retryable, and failed identically until
    // the retries ran out. The server here drains the upload steadily for
    // ~4 s against a 3 s idle timeout: comfortably under the drain for the
    // OLD code (which aborts at its first callback past the timeout -- upload
    // progress never moved anything), and the 3 s idle is the stall an
    // 8-way parallel ctest may inflict on the client thread between progress
    // callbacks before this test reports a starvation flake instead of the
    // invariant it exists to prove.
    //
    // The tiny server receive window does not keep curl writing on Linux:
    // send-buffer autotuning lets the client socket absorb ~1.6 MiB of the
    // body at once, so ulnow reaches its end almost immediately and then sits
    // still for the ~5 s the kernel spends draining it. The kernel's send
    // queue shrinking has to count as progress too -- which is the other half
    // of the invariant this test pins down.
    SlowReadServer server;
    HttpClient http;
    HttpRequest request;
    request.url = server.url();
    request.body = std::string(2ull << 20, 'x');  // 2 MiB: ~64 read slices
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(0);  // streaming shape: idle-only
    request.idle_timeout = std::chrono::milliseconds(3000);

    // Streaming mode hands the body to the sink -- response.body stays empty.
    std::string body;
    HttpResponse response;
    std::string failure;
    try {
        response = http.StreamPost(request, [](int, const std::vector<HttpHeader>&) {},
                                   [&body](std::string_view chunk) {
                                       body.append(chunk);
                                       return true;
                                   });
    } catch (const HttpError& error) {
        failure = error.what();
    }
    INFO("transfer failed: " << failure);
    CHECK(failure.empty());
    CHECK(response.status == 200);
    CHECK(body == "ok");
}

// --- compression and conditional requests ----------------------------------------

namespace {

// `text` as a gzip member (zlib's deflate with the gzip wrapper).
std::string Gzip(const std::string& text) {
    z_stream stream{};
    // 15 window bits + 16: the gzip wrapper rather than zlib's.
    REQUIRE(deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK);
    std::string out(deflateBound(&stream, text.size()), '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(text.data()));
    stream.avail_in = static_cast<uInt>(text.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    REQUIRE(deflate(&stream, Z_FINISH) == Z_STREAM_END);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

bool LibcurlDecodesGzip() {
    return (curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_LIBZ) != 0;
}

HttpRequest LoopbackGet(const minimal::test::LoopbackHttpServer& server) {
    HttpRequest request;
    request.url = server.url("/v1/models");
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(5000);
    return request;
}

}  // namespace

TEST_CASE("a buffered GET advertises compression and gets the body decoded",
          "[http_client][compression]") {
    if (!LibcurlDecodesGzip()) SKIP("this libcurl was built without zlib");
    const std::string json = R"({"data":[{"id":"compressed-model"}]})";
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "application/json", Gzip(json), {"Content-Encoding: gzip"})});

    const HttpResponse response = HttpClient{}.Get(LoopbackGet(server));

    CHECK(response.status == 200);
    CHECK(response.body == json);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests.front().find("Accept-Encoding:") != std::string::npos);
    CHECK(requests.front().find("gzip") != std::string::npos);
}

TEST_CASE("the body cap counts decoded bytes: a small gzip that inflates past it is refused",
          "[http_client][compression]") {
    if (!LibcurlDecodesGzip()) SKIP("this libcurl was built without zlib");
    // 4 MiB of zeros is a few KiB of gzip: well under the cap on the wire.
    const std::string bomb = Gzip(std::string(4 * minimal::common::kMiB, '0'));
    REQUIRE(bomb.size() < 64 * minimal::common::kKiB);
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "application/json", bomb, {"Content-Encoding: gzip"})});
    HttpRequest request = LoopbackGet(server);
    request.max_response_bytes = minimal::common::kMiB;

    try {
        (void)HttpClient{}.Get(request);
        FAIL("expected the decoded body to hit the cap");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::LocalFailure);
        CHECK(std::string(error.what()).find("response body exceeded 1 MiB") != std::string::npos);
    }
}

TEST_CASE("the early abort weighs wire bytes: an encoded body within the decoded cap arrives",
          "[http_client][compression]") {
    if (!LibcurlDecodesGzip()) SKIP("this libcurl was built without zlib");
    // Incompressible bytes grow under gzip: the Content-Length (wire) is
    // past the cap while the decoded body is exactly at it.
    std::string noise(64 * minimal::common::kKiB, '\0');
    std::uint32_t state = 0x9e3779b9U;
    for (char& byte : noise) {
        state = state * 1664525U + 1013904223U;  // an LCG: deterministic noise
        byte = static_cast<char>(state >> 24);
    }
    const std::string wire = Gzip(noise);
    REQUIRE(wire.size() > noise.size());
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "application/octet-stream", wire, {"Content-Encoding: gzip"})});
    HttpRequest request = LoopbackGet(server);
    request.max_response_bytes = noise.size();

    const HttpResponse response = HttpClient{}.Get(request);
    CHECK(response.status == 200);
    CHECK(response.body == noise);
}

TEST_CASE("a streaming POST does not ask for compression", "[http_client][compression]") {
    // A compressing server that does not flush per event would hold SSE
    // events back; the stream stays uncompressed.
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "text/event-stream", "data: {}\n\n")});
    HttpRequest request = LoopbackGet(server);
    request.body = "{}";
    std::string received;
    (void)HttpClient{}.StreamPost(
        request, [](int, const std::vector<HttpHeader>&) {},
        [&received](std::string_view chunk) {
            received.append(chunk);
            return true;
        });
    CHECK(received == "data: {}\n\n");
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests.front().find("Accept-Encoding:") == std::string::npos);
}

TEST_CASE("a streaming POST is not refused for a stated length past the Post cap",
          "[http_client]") {
    // The buffered modes' early abort applied to streaming too, though its
    // sink owns the bytes: the stream was refused before its first event.
    std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: ";
    // Past the old early abort's threshold (the cap plus its framing slack),
    // not just the cap: below it the old code never refused.
    response += std::to_string(kMaxPostBodyBytes + kMaxPostBodyBytes / kEncodedFramingShare +
                               kEncodedFramingFloorBytes + 1);
    response += "\r\nConnection: close\r\n\r\ndata: {}\n\n";
    LoopbackServer server({response});
    HttpRequest request;
    request.url = server.url();
    request.body = "{}";
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(10000);
    std::string received;
    try {
        (void)HttpClient{}.StreamPost(
            request, [](int, const std::vector<HttpHeader>&) {},
            [&received](std::string_view chunk) {
                received.append(chunk);
                return true;
            });
    } catch (const HttpError& error) {
        // The server closes short of its stated length: that, not a cap.
        CHECK(std::string(error.what()).find("exceeded") == std::string::npos);
    }
    CHECK(received == "data: {}\n\n");
}

TEST_CASE("a sink that throws reaches the caller, not libcurl's C frames", "[http_client]") {
    // Unwinding through curl_easy_perform is undefined; the callback stores
    // the exception and the transfer rethrows it once curl has returned.
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "text/event-stream", "data: {}\n\n")});
    HttpRequest request = LoopbackGet(server);
    request.body = "{}";
    struct SinkFailure : std::runtime_error {
        using std::runtime_error::runtime_error;
    };
    CHECK_THROWS_AS(HttpClient{}.StreamPost(
                        request, [](int, const std::vector<HttpHeader>&) {},
                        [](std::string_view) -> bool { throw SinkFailure("sink broke"); }),
                    SinkFailure);
}

TEST_CASE("a conditional GET sends its validators back; 304 is not_modified with no body",
          "[http_client][conditional]") {
    minimal::test::LoopbackHttpServer server(
        {minimal::test::HttpResponseOf(200, "OK", "application/json", R"({"data":[]})",
                                       {"ETag: \"v1\"",
                                        "Last-Modified: Sun, 27 Dec 2026 10:00:00 GMT"}),
         minimal::test::HttpResponseOf(304, "Not Modified", "", "", {"ETag: \"v1\""})});

    const HttpResponse first = HttpClient{}.Get(LoopbackGet(server));
    CHECK_FALSE(first.not_modified());
    const HttpValidators stored = first.validators();
    CHECK(stored.etag == "\"v1\"");
    CHECK(stored.last_modified == "Sun, 27 Dec 2026 10:00:00 GMT");

    HttpRequest again = LoopbackGet(server);
    again.validators = stored;
    const HttpResponse second = HttpClient{}.Get(again);
    CHECK(second.not_modified());
    CHECK(second.body.empty());
    CHECK(second.validators().etag == "\"v1\"");
    const auto requests = server.requests();
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].find("If-None-Match") == std::string::npos);
    CHECK(requests[1].find("If-None-Match: \"v1\"") != std::string::npos);
    CHECK(requests[1].find("If-Modified-Since: Sun, 27 Dec 2026 10:00:00 GMT") !=
          std::string::npos);

    // The 304 named only its ETag: merged into the stored pair, the
    // Last-Modified it left out stands (RFC 9111 4.3.4) -- the next
    // conditional request still sends both.
    HttpValidators merged = stored;
    merged.Update(second.validators());
    CHECK(merged.etag == "\"v1\"");
    CHECK(merged.last_modified == "Sun, 27 Dec 2026 10:00:00 GMT");
}

TEST_CASE("a 304's validators replace only the stored ones it names",
          "[http_client][conditional]") {
    const HttpValidators stored{"\"v1\"", "Sun, 27 Dec 2026 10:00:00 GMT"};
    HttpValidators etag_only = stored;
    etag_only.Update(HttpValidators{"\"v2\"", ""});
    CHECK(etag_only.etag == "\"v2\"");
    CHECK(etag_only.last_modified == "Sun, 27 Dec 2026 10:00:00 GMT");
    HttpValidators date_only = stored;
    date_only.Update(HttpValidators{"", "Mon, 28 Dec 2026 10:00:00 GMT"});
    CHECK(date_only.etag == "\"v1\"");
    CHECK(date_only.last_modified == "Mon, 28 Dec 2026 10:00:00 GMT");
    HttpValidators neither = stored;
    neither.Update(HttpValidators{});
    CHECK(neither.etag == stored.etag);
    CHECK(neither.last_modified == stored.last_modified);
}

// --- StreamGet: a 2xx body to the sink as it arrives ----------------------------

namespace {

// One connection, answered in `pieces` with a pause between them -- each a
// write of its own, so the client's sink sees them apart -- and then held
// open, sending nothing more, until the test ends: a download that stalls
// part-way.
class PacedServer {
public:
    explicit PacedServer(std::vector<std::string> pieces) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        REQUIRE(::listen(listen_fd_, 1) == 0);
        socklen_t length = sizeof(address);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this, pieces = std::move(pieces)] { Serve(pieces); });
    }
    ~PacedServer() {
        done_ = true;
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        thread_.join();
    }
    PacedServer(const PacedServer&) = delete;
    PacedServer& operator=(const PacedServer&) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/api.json"; }

private:
    void Serve(const std::vector<std::string>& pieces) {
        timeval tv{5, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) return;
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string request;
        char buffer[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            request.append(buffer, static_cast<std::size_t>(n));
        }
        for (const auto& piece : pieces) {
            if (done_) break;
#ifdef MSG_NOSIGNAL
            (void)::send(fd, piece.data(), piece.size(), MSG_NOSIGNAL);
#else
            (void)::send(fd, piece.data(), piece.size(), 0);
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        while (!done_) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ::close(fd);
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> done_{false};
    std::thread thread_;
};

// A chunked 200's head, and one HTTP chunk of `data`.
const std::string kChunkedHead =
    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n";
std::string HttpChunk(std::string_view data) {
    char size[32];
    std::snprintf(size, sizeof(size), "%zx\r\n", data.size());
    std::string out = size;
    out.append(data);
    out.append("\r\n");
    return out;
}

HttpRequest StreamRequest(std::string url) {
    HttpRequest request;
    request.url = std::move(url);
    request.connect_timeout = std::chrono::milliseconds(2000);
    request.request_timeout = std::chrono::milliseconds(10000);
    return request;
}

}  // namespace

TEST_CASE("a streamed GET hands a 2xx body to its sink as it arrives", "[http_client][stream_get]") {
    PacedServer server({kChunkedHead + HttpChunk("{\"a\":"), HttpChunk("[1,2,"), HttpChunk("3]}"),
                        "0\r\n\r\n"});
    std::vector<std::string> chunks;
    const HttpResponse response =
        HttpClient{}.StreamGet(StreamRequest(server.url()), [&chunks](std::string_view chunk) {
            chunks.emplace_back(chunk);
            return true;
        });
    CHECK(response.status == 200);
    CHECK(response.body.empty());  // the sink had it
    std::string whole;
    for (const auto& chunk : chunks) whole += chunk;
    CHECK(whole == "{\"a\":[1,2,3]}");
    CHECK(chunks.size() == 3);  // as it arrived, not once at the end
}

TEST_CASE("a streamed GET hands its sink the decoded body", "[http_client][stream_get][compression]") {
    if (!LibcurlDecodesGzip()) SKIP("this libcurl was built without zlib");
    const std::string json = R"({"data":[{"id":"compressed-model"}]})";
    minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
        200, "OK", "application/json", Gzip(json), {"Content-Encoding: gzip"})});
    std::string received;
    const HttpResponse response =
        HttpClient{}.StreamGet(LoopbackGet(server), [&received](std::string_view chunk) {
            received.append(chunk);
            return true;
        });
    CHECK(response.status == 200);
    CHECK(received == json);
}

TEST_CASE("a streamed GET's cap counts decoded bytes, and an empty 2xx body feeds nothing",
          "[http_client][stream_get][compression]") {
    if (LibcurlDecodesGzip()) {
        // A few KiB of gzip that inflates past the cap.
        minimal::test::LoopbackHttpServer server({minimal::test::HttpResponseOf(
            200, "OK", "application/json", Gzip(std::string(4 * minimal::common::kMiB, '0')),
            {"Content-Encoding: gzip"})});
        HttpRequest request = LoopbackGet(server);
        request.max_response_bytes = minimal::common::kMiB;
        std::size_t received = 0;
        try {
            (void)HttpClient{}.StreamGet(request, [&received](std::string_view chunk) {
                received += chunk.size();
                return true;
            });
            FAIL("expected the decoded body to hit the cap");
        } catch (const HttpError& error) {
            CHECK(error.kind() == HttpErrorKind::LocalFailure);
            CHECK(std::string(error.what()).find("response body exceeded 1 MiB") !=
                  std::string::npos);
        }
        CHECK(received <= minimal::common::kMiB);
    }
    minimal::test::LoopbackHttpServer empty(
        {minimal::test::HttpResponseOf(200, "OK", "application/json", "")});
    bool sink_called = false;
    const HttpResponse response =
        HttpClient{}.StreamGet(LoopbackGet(empty), [&sink_called](std::string_view) {
            sink_called = true;
            return true;
        });
    CHECK(response.status == 200);
    CHECK_FALSE(sink_called);
}

TEST_CASE("a streamed GET buffers another status's body for the error report",
          "[http_client][stream_get]") {
    minimal::test::LoopbackHttpServer server(
        {minimal::test::HttpResponseOf(503, "Service Unavailable", "text/plain", "down for maintenance")});
    bool sink_called = false;
    const HttpResponse response =
        HttpClient{}.StreamGet(LoopbackGet(server), [&sink_called](std::string_view) {
            sink_called = true;
            return true;
        });
    CHECK(response.status == 503);
    CHECK(response.body == "down for maintenance");
    CHECK_FALSE(sink_called);
}

TEST_CASE("a streamed GET's cap counts every chunk: past it mid-stream is a LocalFailure",
          "[http_client][stream_get]") {
    // Chunked: no Content-Length for an early abort. The first piece is
    // within the cap and reaches the sink; the second takes the total past it.
    const std::string piece(600, 'x');
    PacedServer server({kChunkedHead + HttpChunk(piece), HttpChunk(piece), HttpChunk(piece),
                        "0\r\n\r\n"});
    HttpRequest request = StreamRequest(server.url());
    request.max_response_bytes = 1000;
    std::size_t received = 0;
    try {
        (void)HttpClient{}.StreamGet(request, [&received](std::string_view chunk) {
            received += chunk.size();
            return true;
        });
        FAIL("expected the cap to end the transfer");
    } catch (const HttpError& error) {
        CHECK(error.kind() == HttpErrorKind::LocalFailure);
        CHECK(std::string(error.what()).find("response body exceeded 1000 bytes") !=
              std::string::npos);
    }
    CHECK(received == piece.size());
}

TEST_CASE("a streamed GET is cancelled mid-stream by its sink, should_abort, or a sink's throw",
          "[http_client][stream_get]") {
    const std::vector<std::string> stalls = {kChunkedHead + HttpChunk("{\"a\":[1,")};
    SECTION("the sink's false") {
        PacedServer server(stalls);
        try {
            (void)HttpClient{}.StreamGet(StreamRequest(server.url()),
                                         [](std::string_view) { return false; });
            FAIL("expected the sink to cancel the transfer");
        } catch (const HttpError& error) {
            CHECK(error.kind() == HttpErrorKind::Cancelled);
        }
    }
    SECTION("should_abort, while the download stalls") {
        PacedServer server(stalls);
        std::atomic<bool> stop{false};
        HttpRequest request = StreamRequest(server.url());
        request.should_abort = [&stop] { return stop.load(); };
        const auto started = std::chrono::steady_clock::now();
        try {
            (void)HttpClient{}.StreamGet(request, [&stop](std::string_view) {
                stop = true;  // the first chunk arrived: abandon the rest
                return true;
            });
            FAIL("expected should_abort to cancel the transfer");
        } catch (const HttpError& error) {
            CHECK(error.kind() == HttpErrorKind::Cancelled);
            CHECK(std::string(error.what()) == "aborted by caller");
        }
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    }
    SECTION("the sink's throw") {
        PacedServer server(stalls);
        struct ParseFailure : std::runtime_error {
            using std::runtime_error::runtime_error;
        };
        CHECK_THROWS_AS(HttpClient{}.StreamGet(StreamRequest(server.url()),
                                               [](std::string_view) -> bool {
                                                   throw ParseFailure("not json");
                                               }),
                        ParseFailure);
    }
}

TEST_CASE("a streamed GET's 304 hands its sink nothing", "[http_client][stream_get][conditional]") {
    minimal::test::LoopbackHttpServer server(
        {minimal::test::HttpResponseOf(304, "Not Modified", "", "", {"ETag: \"v1\""})});
    HttpRequest request = LoopbackGet(server);
    request.validators.etag = "\"v1\"";
    bool sink_called = false;
    const HttpResponse response = HttpClient{}.StreamGet(request, [&sink_called](std::string_view) {
        sink_called = true;
        return true;
    });
    CHECK(response.not_modified());
    CHECK(response.validators().etag == "\"v1\"");
    CHECK_FALSE(sink_called);
    const auto requests = server.requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests.front().find("If-None-Match: \"v1\"") != std::string::npos);
}

TEST_CASE("a stream's first-byte limit holds without an idle limit", "[http_client][invariant]") {
    // The progress callback was installed only for an idle limit, and it
    // returned before the first-byte check when there was none: a stream with
    // first_byte_timeout and idle_timeout 0 waited on a silent server forever.
    // The server here answers nothing; only request_timeout (the backstop this
    // test needs should the bound fail again) would end it otherwise, with
    // curl's own message rather than the callback's.
    PacedServer server({});
    HttpRequest request = StreamRequest(server.url());
    request.idle_timeout = std::chrono::milliseconds(0);
    request.first_byte_timeout = std::chrono::milliseconds(200);
    std::string failure;
    HttpErrorKind kind = HttpErrorKind::LocalFailure;
    try {
        (void)HttpClient{}.StreamPost(request, [](int, const std::vector<HttpHeader>&) {},
                                      [](std::string_view) { return true; });
    } catch (const HttpError& error) {
        failure = error.what();
        kind = error.kind();
    }
    CHECK(kind == HttpErrorKind::Timeout);
    // Named as the limit that fired, not the idle one there is none of.
    CHECK(failure.find("first-byte timeout") != std::string::npos);
}
