#pragma once

// One-shot loopback HTTP server for tests that exercise a real HTTP client:
// one canned response per accepted connection, in order, each optionally
// held back by `delay` (a slow server). Each request's head
// (request line + headers) is recorded, so a test can check what was sent --
// the URL a paginating client built, the auth header it carried.

#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace minimal::test {

class LoopbackHttpServer {
public:
    explicit LoopbackHttpServer(std::vector<std::string> responses,
                                std::chrono::milliseconds delay = std::chrono::milliseconds(0))
        : responses_(std::move(responses)), delay_(delay) {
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

    ~LoopbackHttpServer() {
        if (listen_fd_ >= 0) {
            // shutdown() first: on Linux, close() alone does not wake a thread
            // blocked in accept(), and the join below would hang forever.
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) thread_.join();
    }

    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    std::string url(std::string_view path = "/") const {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }

    // The heads of the requests received so far, in arrival order.
    std::vector<std::string> requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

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
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    void Serve() {
        timeval tv{5, 0};
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (const auto& response : responses_) {
            int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) return;
            std::string request;
            char buffer[4096];
            while (request.find("\r\n\r\n") == std::string::npos) {
                ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                request.append(buffer, static_cast<std::size_t>(n));
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                requests_.push_back(request.substr(0, request.find("\r\n\r\n")));
            }
            if (delay_.count() > 0) std::this_thread::sleep_for(delay_);
            SendAll(fd, response);
            ::close(fd);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::vector<std::string> responses_;
    std::chrono::milliseconds delay_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<std::string> requests_;
};

// A loopback HTTP server that never answers: it accepts a request and holds
// the connection open, unanswered, until destroyed. For a client that must
// stop on its own signal rather than run out its timeout -- the test knows
// the request is in flight once AcceptRequest returned.
class SilentHttpServer {
public:
    SilentHttpServer() {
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
    }
    ~SilentHttpServer() {
        if (connection_fd_ >= 0) ::close(connection_fd_);
        if (listen_fd_ >= 0) ::close(listen_fd_);
    }
    SilentHttpServer(const SilentHttpServer&) = delete;
    SilentHttpServer& operator=(const SilentHttpServer&) = delete;

    std::string url(std::string_view path = "/") const {
        return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
    }

    // Accepts one connection and reads its request head, within `wait`; true
    // once the request is in. The connection then stays open, unanswered --
    // until a later call, which drops it for the one it accepts.
    bool AcceptRequest(std::chrono::milliseconds wait) {
        const auto deadline = std::chrono::steady_clock::now() + wait;
        const auto left = [&deadline] {
            return static_cast<int>(std::max<std::int64_t>(
                0, std::chrono::duration_cast<std::chrono::milliseconds>(
                       deadline - std::chrono::steady_clock::now())
                       .count()));
        };
        // Readable before the deadline. A signal landing on this thread
        // (EINTR) waits again for what is left rather than failing the wait.
        const auto ready = [&](int fd) {
            while (std::chrono::steady_clock::now() < deadline) {
                pollfd waiting{fd, POLLIN, 0};
                const int rc = ::poll(&waiting, 1, left());
                if (rc == 1) return true;
                if (rc < 0 && errno == EINTR) continue;
                return false;
            }
            return false;
        };
        if (connection_fd_ >= 0) {
            ::close(connection_fd_);
            connection_fd_ = -1;
        }
        if (!ready(listen_fd_)) return false;
        do {
            connection_fd_ = ::accept(listen_fd_, nullptr, nullptr);
        } while (connection_fd_ < 0 && errno == EINTR);
        if (connection_fd_ < 0) return false;
        // A head this large is no client the tests drive: refused rather than
        // read without bound.
        constexpr std::size_t kMaxRequestHeadBytes = 1 << 20;
        std::string request;
        char buffer[4096];
        while (request.find("\r\n\r\n") == std::string::npos) {
            if (request.size() > kMaxRequestHeadBytes || !ready(connection_fd_)) return false;
            ssize_t n = 0;
            do {
                n = ::recv(connection_fd_, buffer, sizeof(buffer), 0);
            } while (n < 0 && errno == EINTR);
            if (n <= 0) return false;
            request.append(buffer, static_cast<std::size_t>(n));
        }
        return true;
    }

private:
    int listen_fd_ = -1;
    int connection_fd_ = -1;
    int port_ = 0;
};

inline std::string HttpResponseOf(int status, std::string_view status_text,
                                  std::string_view content_type, std::string_view body,
                                  std::vector<std::string> extra_headers = {}) {
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(status_text) + "\r\n";
    if (!content_type.empty()) out += "Content-Type: " + std::string(content_type) + "\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    for (const auto& header : extra_headers) out += header + "\r\n";
    out += "Connection: close\r\n\r\n";
    out += std::string(body);
    return out;
}

}  // namespace minimal::test
