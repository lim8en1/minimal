// The memory view's endpoint, Provided as "memory.endpoint" (plugin_endpoint.hpp's
// PluginEndpoint convention). Unary only; every payload names the focused
// session, whose project the server resolves. A tab has no session until its
// first message, so the payload may also carry "project_root": the directory
// that tab's session will start in, the same one CreateSession would be given.
// A known session wins; with neither, the answer is global-only. Trust gates a
// project either way.
//
//   list    {"session_id", "project_root"?} -> {"budget": {"used", "total"}, "project_root",
//                               "project_trusted", "untrusted_entries",
//                               "not_loaded" (only when > 0: entries past the scan cap),
//                               "entries": [{"name", "type", "scope", "pinned",
//                                            "tokens", "description", "preview",
//                                            "error"}]}
//   get     {"session_id", "name", "type", "scope"} -> {"entry": {... + "body", "path"}}
//                                                     | {"error"}
//   delete  {"session_id", "name", "type", "scope"} -> {"ok": true} | {"ok": false, "error"}

#include <algorithm>

#include "memory_runtime.hpp"
#include "minimal/plugins/plugin_endpoint.hpp"

namespace minimal::memory {
namespace {

std::string Dump(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

nlohmann::json Summary(const Entry& entry) {
    nlohmann::json j{{"name", entry.name},
                     {"type", TypeName(entry.type)},
                     {"scope", ScopeName(entry.scope)},
                     {"pinned", entry.pinned},
                     {"tokens", CostTokens(entry)},
                     {"description", entry.description},
                     {"preview", entry.preview}};
    if (!entry.error.empty()) j["error"] = entry.error;
    return j;
}

class MemoryEndpoint final : public plugins::PluginEndpoint {
public:
    explicit MemoryEndpoint(std::shared_ptr<MemoryRuntime> runtime) : runtime_(std::move(runtime)) {}

    std::string Call(const std::string& method, const std::string& json_payload) override {
        const nlohmann::json payload =
            json_payload.empty() ? nlohmann::json::object()
                                 : nlohmann::json::parse(json_payload, nullptr, false);
        // A delete answers {"ok", "error"}; every other method {"error"}.
        const auto refuse = [&method](const std::string& error) {
            return Dump(method == "delete" ? nlohmann::json{{"ok", false}, {"error", error}}
                                           : nlohmann::json{{"error", error}});
        };
        if (!payload.is_object()) return refuse("payload must be a JSON object");
        // Checked here, so the reads below cannot throw on a mistyped field
        // and turn a bad payload into an RPC failure.
        for (const char* field : {"session_id", "project_root", "name", "type", "scope"}) {
            const auto it = payload.find(field);
            if (it == payload.end() || it->is_string()) continue;
            return refuse(std::string(field) + " must be a string");
        }
        const Locations where = LocationsOf(payload);
        if (method == "list") return List(where);
        if (method == "get") return Get(where, payload);
        if (method == "delete") return Delete(where, payload);
        return Dump({{"error", "unknown method: " + method}});
    }

    bool Subscribe(const std::string&, const std::string&,
                   std::shared_ptr<plugins::PluginSubscriptionSink>) override {
        return false;  // the view re-fetches after its own changes
    }

private:
    Locations LocationsOf(const nlohmann::json& payload) const {
        const std::string session = payload.value("session_id", "");
        auto root = session.empty() ? std::nullopt : runtime_->RootOf(session);
        if (!root) {
            const std::filesystem::path given = payload.value("project_root", "");
            if (given.is_absolute()) root = given;
        }
        return runtime_->LocationsFor(root.value_or(std::filesystem::path()));
    }

    // The entry the payload names, among what the session sees.
    static std::optional<Entry> Named(const Locations& where, const nlohmann::json& payload) {
        const std::string name = payload.value("name", "");
        const std::string type = payload.value("type", "");
        const std::string scope = payload.value("scope", "");
        for (auto& entry : ScanVisible(where)) {
            if (entry.name == name && TypeName(entry.type) == type &&
                ScopeName(entry.scope) == scope) {
                return entry;
            }
        }
        return std::nullopt;
    }

    std::string List(const Locations& where) const {
        std::size_t not_loaded = 0;
        const auto entries = ScanVisible(where, &not_loaded);
        nlohmann::json list = nlohmann::json::array();
        for (const auto& entry : entries) list.push_back(Summary(entry));
        nlohmann::json out{{"budget", {{"used", TotalTokens(entries)},
                                       {"total", runtime_->Settings()->budget_tokens}}},
                           {"project_root", where.project_root.string()},
                           {"project_trusted", where.project_trusted},
                           {"entries", std::move(list)}};
        if (!where.project_root.empty() && !where.project_trusted) {
            out["untrusted_entries"] = CountProjectEntries(where.project_root);
        }
        if (not_loaded > 0) out["not_loaded"] = not_loaded;
        return Dump(out);
    }

    static std::string Get(const Locations& where, const nlohmann::json& payload) {
        const auto entry = Named(where, payload);
        if (!entry) return Dump({{"error", "no such entry"}});
        // Re-read since the scan: gone or broken now is said, not an empty body.
        const auto body = ReadBody(*entry);
        if (!body) return Dump({{"error", "the entry cannot be read"}});
        nlohmann::json j = Summary(*entry);
        j["body"] = *body;
        j["path"] = entry->path.string();
        return Dump({{"entry", j}});
    }

    std::string Delete(const Locations& where, const nlohmann::json& payload) {
        std::lock_guard<std::mutex> lock(runtime_->write_mu);
        const auto entry = Named(where, payload);
        if (!entry) return Dump({{"ok", false}, {"error", "no such entry"}});
        std::string error;
        if (!DeleteEntry(*entry, error)) return Dump({{"ok", false}, {"error", error}});
        return Dump({{"ok", true}});
    }

    std::shared_ptr<MemoryRuntime> runtime_;
};

}  // namespace

std::unique_ptr<plugins::PluginEndpoint> MakeMemoryEndpoint(std::shared_ptr<MemoryRuntime> runtime) {
    return std::make_unique<MemoryEndpoint>(std::move(runtime));
}

}  // namespace minimal::memory
