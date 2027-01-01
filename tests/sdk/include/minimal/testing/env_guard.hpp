#pragma once

// Sets (or, given nullptr, unsets) one environment variable for a scope and
// restores what was there. ProxyEnv clears every proxy variable libcurl
// reads, so a test that routes through a proxy (or must not) is not decided
// by the caller's own environment.

#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

namespace minimal::testing {

class ScopedEnv {
public:
    ScopedEnv(std::string name, const char* value) : name_(std::move(name)) {
        if (const char* old = std::getenv(name_.c_str())) saved_ = old;
        if (value != nullptr) {
            ::setenv(name_.c_str(), value, 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    ~ScopedEnv() {
        if (saved_) {
            ::setenv(name_.c_str(), saved_->c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    std::string name_;
    std::optional<std::string> saved_;
};

struct ProxyEnv {
    ScopedEnv http{"http_proxy", nullptr};
    ScopedEnv http_upper{"HTTP_PROXY", nullptr};
    ScopedEnv https{"https_proxy", nullptr};
    ScopedEnv https_upper{"HTTPS_PROXY", nullptr};
    ScopedEnv all{"all_proxy", nullptr};
    ScopedEnv all_upper{"ALL_PROXY", nullptr};
    ScopedEnv no_proxy{"no_proxy", nullptr};
    ScopedEnv no_proxy_upper{"NO_PROXY", nullptr};
};

}  // namespace minimal::testing
