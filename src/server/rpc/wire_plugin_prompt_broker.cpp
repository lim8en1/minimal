#include "minimal/rpc/wire_plugin_prompt_broker.hpp"

#include <utility>

#include "minimal/common/utf8.hpp"
#include "minimal/llm/json_depth.hpp"
#include "minimal/rpc/policy.hpp"

namespace minimal::rpc {

WirePluginPromptBroker::WirePluginPromptBroker(std::string session_id, EventBroadcaster& queue,
                                               PendingRequests& pending,
                                               std::chrono::milliseconds unattended_timeout)
    : prompt_(std::move(session_id), queue, pending, unattended_timeout, "prompt-",
              /*turn_scoped=*/true) {}

tools::PromptResult WirePluginPromptBroker::Prompt(const tools::PromptRequest& request) {
    const auto reply = prompt_.AskDetailed<PluginPromptAnswer>(
        [&request](v1::ServerEvent& event, const std::string& request_id) {
            auto* wire = event.mutable_plugin_prompt();
            wire->set_request_id(request_id);
            wire->set_kind(common::ScrubUtf8(request.kind));  // a proto string must be UTF-8
            wire->set_payload_json(
                request.payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        });
    tools::PromptResult result;
    if (!reply.answer) {
        result.outcome = reply.timed_out ? tools::PromptOutcome::TimedOut
                                         : tools::PromptOutcome::Cancelled;
        return result;
    }
    result.outcome = reply.answer->outcome;
    if (result.outcome != tools::PromptOutcome::Answered) return result;

    // Fail closed on a malformed answer: the user's intent cannot be read, so
    // it is "not answered", the same rule an unoffered option gets in
    // WireConfirmationBroker.
    const std::string& json = reply.answer->answer_json;
    // The byte cap does not bound nesting, and 256 KiB of `[` overflows the
    // stack (see JsonDepthWithinLimit): a client's answer is wire JSON too.
    if (json.size() > kMaxPluginPromptAnswerBytes || !llm::JsonDepthWithinLimit(json)) {
        result.outcome = tools::PromptOutcome::Dismissed;
        return result;
    }
    result.answer = nlohmann::json::parse(json, nullptr, /*allow_exceptions=*/false);
    if (result.answer.is_discarded()) {
        result.answer = nullptr;
        result.outcome = tools::PromptOutcome::Dismissed;
    }
    return result;
}

}  // namespace minimal::rpc
