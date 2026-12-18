#include "export_method.hpp"

#include <nlohmann/json.hpp>

#include "transcript_fetch.hpp"

namespace minimal::session_export {
namespace {

using minimal::plugins::PluginRefusal;

bool Flag(const nlohmann::json& args, const char* key, bool fallback) {
    const auto it = args.find(key);
    if (it == args.end()) return fallback;
    if (!it->is_boolean()) throw PluginRefusal(std::string("\"") + key + "\" is true or false");
    return it->get<bool>();
}

}  // namespace

ExportRequest ParseExportRequest(const std::string& json_args) {
    const auto args = nlohmann::json::parse(json_args.empty() ? "{}" : json_args, nullptr,
                                            /*allow_exceptions=*/false);
    if (!args.is_object()) throw PluginRefusal("the arguments are not a JSON object");
    ExportRequest request;
    const auto id = args.find("session_id");
    if (id == args.end() || !id->is_string() || id->get<std::string>().empty()) {
        throw PluginRefusal("needs \"session_id\": the session to export");
    }
    request.session_id = id->get<std::string>();
    if (const auto format = args.find("format"); format != args.end()) {
        if (!format->is_string() || (*format != "markdown" && *format != "text")) {
            throw PluginRefusal("\"format\" is \"markdown\" or \"text\"");
        }
        request.plain_text = *format == "text";
    }
    request.thinking = Flag(args, "include_thinking", request.thinking);
    request.tool_calls = Flag(args, "include_tools", request.tool_calls);
    request.from_compaction = Flag(args, "from_compaction", request.from_compaction);
    return request;
}

ExportOptions OptionsFor(const ExportRequest& request, const Transcript& transcript) {
    ExportOptions options;
    options.thinking = request.thinking;
    options.tool_calls = request.tool_calls;
    options.plain_text = request.plain_text;
    options.session_id = request.session_id;
    // The modal's start rows, oldest first: the last is the latest compaction
    // that folded something, or "from start" when there is none.
    if (request.from_compaction) options.compaction = BuildStartPoints(transcript).back().compaction;
    return options;
}

std::string ExportMethod::Call(const std::string& json_args) {
    const ExportRequest request = ParseExportRequest(json_args);
    if (api_ == nullptr) throw PluginRefusal("no server to read the session from");
    const auto transcript = FetchTranscript(*api_, request.session_id);
    if (!transcript) {
        throw PluginRefusal("could not read session " + request.session_id +
                            " -- no such session, or the server did not answer");
    }
    return Render(*transcript, OptionsFor(request, *transcript)).document;
}

}  // namespace minimal::session_export
