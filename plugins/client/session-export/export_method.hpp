#pragma once

// `minimal plugin call session-export export '{"session_id": ...}'`: the
// transcript /export writes, printed instead -- the shell's redirect is the
// file. The same read (transcript_fetch.hpp) and render (export_render.hpp)
// as the modal.

#include <optional>
#include <string>
#include <string_view>

#include "export_render.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/plugin_method.hpp"

namespace minimal::session_export {

// The arguments, checked: a PluginRefusal names the first one that is wrong.
//   session_id        required
//   format            "markdown" (default) or "text"
//   include_thinking  default false   (the modal's defaults)
//   tools             "full" (default), "brief" or "none" (ToolCalls)
//   from_compaction   default false: true starts at the latest compaction --
//                     its summary, then what followed -- or at the start
//                     when the session has none
//   last              a positive integer: only the newest this many messages
//                     are read (a tool result is a message of its own)
struct ExportRequest {
    std::string session_id;
    bool plain_text = false;
    bool thinking = false;
    ToolCalls tools = ToolCalls::kFull;
    bool from_compaction = false;
    std::optional<int> last;
};

ExportRequest ParseExportRequest(const std::string& json_args);

// The options a request renders `transcript` with.
ExportOptions OptionsFor(const ExportRequest& request, const Transcript& transcript);

class ExportMethod final : public client::plugins::PluginMethod {
public:
    explicit ExportMethod(client::plugins::ClientApi* api) : api_(api) {}

    std::string_view name() const override { return "export"; }
    std::string Call(const std::string& json_args) override;

private:
    client::plugins::ClientApi* api_;
};

}  // namespace minimal::session_export
