#pragma once

// A plugin's server side of the generic client channel: the PluginEndpoint it
// Provides through the ServiceRegistry, and the sink a subscription pushes to.
// Apart from plugin_abi.h so a plugin's hub or endpoint header needs only
// this, not the registration ABI.

#include <memory>
#include <string>
#include <string_view>

namespace minimal::plugins {

// --- The generic client channel (track E5; docs/EXTENSIBILITY.md 2.5) -------
//
// A UI plugin is usually a PAIR: a server-side data source plus a client-side
// view. The wire carries two generic RPCs (PluginCall / PluginSubscribe);
// server-side, they dispatch by plugin_name through the ServiceRegistry to the
// PluginEndpoint the plugin Provided under PluginEndpointServiceName(name).
// Core defines neither payload nor semantics: the JSON both ways is the
// plugin's own.

// "<plugin_name>.endpoint" -- the ServiceRegistry name a plugin's PluginCall/
// PluginSubscribe data source is Provided under. Mirrors PluginRpcServiceName
// (plugin_rpc.hpp) for the same reason: ServiceRegistry is one flat, generic
// void*-typed namespace shared with plain §2.2 services (a plugin may Provide
// both a PluginEndpoint and, say, a BashSessionStateService), so a bare
// plugin_name key would let ANY interface registered under it get
// static_cast to PluginEndpoint by PluginCall's lookup -- a real vtable call
// through the wrong type, not a theoretical mismatch. The suffix makes that
// collision unexpressible (name resolution would refuse two registrations under
// the same key), the same way ".rpc" already does for PluginRpcHandler.
inline std::string PluginEndpointServiceName(std::string_view plugin_name) {
    return std::string(plugin_name) + ".endpoint";
}

// The push side of a subscription. Implemented by the RPC layer; a plugin's
// push source holds it by shared_ptr. Thread-safe. Push returns false once the
// subscriber is gone (stream closed or cancelled) -- a push source must stop
// and drop its reference at that point, which is what makes teardown safe.
class PluginSubscriptionSink {
public:
    virtual ~PluginSubscriptionSink() = default;
    // One payload to the subscriber (JSON, or text a method offers -- see
    // PluginCallResponse.payload). False once the subscriber is gone. Never
    // waits on the client: the RPC's sink queues, and ends a subscriber that
    // falls rpc::kPluginSubscriptionMaxBytes behind.
    virtual bool Push(std::string payload) = 0;
    // True once the subscriber is gone (or End ran): a producer with nothing
    // to push for a while -- an idle connection -- polls this to stop
    // instead of holding its resources until its next Push fails.
    virtual bool Closed() const { return false; }
    // Ends the subscription from the producer's side: the subscriber's
    // stream completes normally once what was pushed is out. For a
    // subscription with a natural end (sdk-tools dropping a client).
    // Idempotent.
    virtual void End() {}
};

// PluginRefusal (minimal/plugins/plugin_refusal.hpp, shared with the client
// host): thrown from PluginEndpoint::Call or ::Subscribe, the RPC answers
// FAILED_PRECONDITION with its reason alone; any other exception is a fault --
// answered INTERNAL and logged.

// What a plugin Provides under PluginEndpointServiceName(its own name) to
// serve the generic channel. Abstract, header-only, pure virtual: the RPC
// layer static_casts ServiceRegistry::Find(...) to this and dispatches
// through the vtable -- no symbol resolution, so RTLD_LOCAL costs nothing.
class PluginEndpoint {
public:
    virtual ~PluginEndpoint() = default;

    // One call, one answer. A PluginRefusal is answered to the caller with
    // its reason; any other throw is contained by the RPC layer and answered
    // as an error -- plugin code is not trusted to return normally, like
    // every other entry point.
    virtual std::string Call(const std::string& method, const std::string& json_payload) = 0;

    // Starts a subscription: the endpoint pushes payloads to `sink` (from any
    // thread it owns) until the subscriber is gone -- Push returning false.
    // Returns false to refuse (unknown method, no such subscription): the RPC
    // answers NOT_FOUND. The sink's lifetime is shared; holding it past the
    // subscriber's disconnect is safe but pointless, since every Push fails.
    virtual bool Subscribe(const std::string& method, const std::string& json_payload,
                           std::shared_ptr<PluginSubscriptionSink> sink) = 0;
};

}  // namespace minimal::plugins
