#include "minimal/sidecar/launch_context.hpp"

#include <mutex>
#include <utility>

namespace minimal::sidecar {
namespace {

std::mutex& IdentityMutex() {
    static std::mutex mu;
    return mu;
}

std::string& Identity() {
    static std::string identity;
    return identity;
}

thread_local LaunchContext t_context;

void SetOrErase(std::map<std::string, std::string>& env, const char* key,
                const std::string& value) {
    if (value.empty()) {
        env.erase(key);
    } else {
        env[key] = value;
    }
}

}  // namespace

void SetServerIdentity(std::string socket_path) {
    std::lock_guard lock(IdentityMutex());
    Identity() = std::move(socket_path);
}

LaunchContext CurrentLaunchContext() { return t_context; }

ScopedLaunchContext::ScopedLaunchContext(LaunchContext context)
    : previous_(std::exchange(t_context, std::move(context))) {}

ScopedLaunchContext::~ScopedLaunchContext() { t_context = std::move(previous_); }

void ApplyLaunchContext(std::map<std::string, std::string>& env, bool shared) {
    std::string identity;
    {
        std::lock_guard lock(IdentityMutex());
        identity = Identity();
    }
    SetOrErase(env, kEnvServer, identity);
    SetOrErase(env, kEnvSessionId, shared ? std::string() : t_context.session_id);
    SetOrErase(env, kEnvGroupId, shared ? std::string() : t_context.group_id);
}

}  // namespace minimal::sidecar
