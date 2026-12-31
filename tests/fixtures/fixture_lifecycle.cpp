// Exercises the lifecycle seams: report_warning at registration and
// minimal_plugin_shutdown at teardown. The shutdown count is exposed through
// the service channel, since a dlopen'd plugin's symbols are private.
//
// Its observer records, beside the shutdown and its own release, the order
// the host called them in ("fixture-lifecycle.order": a snapshot, and
// "fixture-lifecycle.clear_order"). OnSessionCreated waits a while for the
// shutdown before it records: a host that let the shutdown run first is seen
// doing so whichever thread gets there first.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "minimal/agent/session_observer.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/tools/tool_registry.hpp"

namespace {
int g_shutdowns = 0;

struct Order {
    std::mutex mu;
    std::condition_variable cv;
    bool shut_down = false;
    std::vector<std::string> calls;

    void Record(std::string call) {
        std::lock_guard<std::mutex> lock(mu);
        calls.push_back(std::move(call));
    }
};
Order g_order;
// The test's view of g_order, under its lock.
std::function<std::vector<std::string>()> g_snapshot = [] {
    std::lock_guard<std::mutex> lock(g_order.mu);
    return g_order.calls;
};
std::function<void()> g_clear = [] {
    std::lock_guard<std::mutex> lock(g_order.mu);
    g_order.calls.clear();
};

// Long beside a dispatch, short beside a test.
constexpr std::chrono::milliseconds kShutdownWait{300};

class Observer final : public minimal::agent::SessionObserver {
public:
    ~Observer() override { g_order.Record("released"); }
    void OnSessionCreated(const minimal::agent::SessionInfo& info) override {
        {
            std::unique_lock<std::mutex> lock(g_order.mu);
            g_order.cv.wait_for(lock, kShutdownWait, [] { return g_order.shut_down; });
        }
        g_order.Record("created " + info.session_id);
    }
    void OnSessionEnded(const minimal::agent::SessionInfo& info) override {
        g_order.Record("ended " + info.session_id);
    }
};
}  // namespace

extern "C" {
MINIMAL_PLUGIN_ABI_SYMBOLS("fixture-lifecycle")

void minimal_plugin_register_tools(minimal::tools::ToolRegistry&,
                                   const minimal::plugins::PluginRegistrationContext& context) {
    if (context.report_warning) context.report_warning("fixture config is odd");
}

void minimal_plugin_register_services(minimal::plugins::ServiceRegistry& registry,
                                      const minimal::plugins::PluginRegistrationContext&) {
    registry.Provide("fixture-lifecycle.shutdowns", &g_shutdowns);
    registry.Provide("fixture-lifecycle.order", &g_snapshot);
    registry.Provide("fixture-lifecycle.clear_order", &g_clear);
}

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext&) {
    {
        // Every loader opening this .so shares its globals: a shutdown
        // counts from this registration on.
        std::lock_guard<std::mutex> lock(g_order.mu);
        g_order.shut_down = false;
    }
    registry.Register(std::make_shared<Observer>());
}

void minimal_plugin_shutdown() {
    ++g_shutdowns;
    {
        std::lock_guard<std::mutex> lock(g_order.mu);
        g_order.shut_down = true;
        g_order.calls.push_back("shutdown");
    }
    g_order.cv.notify_all();
}
}  // extern "C"
