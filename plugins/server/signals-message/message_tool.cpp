#include "message_tool.hpp"

#include <cctype>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/agent/policy.hpp"
#include "minimal/agent/signal_service.hpp"
#include "minimal/common/utf8.hpp"
#include "session_directory.hpp"

namespace minimal::signals_message {
namespace {

// The one target name that is not a session id.
constexpr const char* kParentTarget = "parent";

tools::ToolResult Error(const std::string& message) {
    return tools::ToolResult{true, message};
}

class MessageSessionTool final : public tools::Tool {
public:
    // `services` is captured at registration and resolved lazily (Find at
    // execute time) per the service contract -- this plugin may load before
    // or after any other, and the registry is sealed long before the first
    // tool call. The registry outlives every session (main owns it), so a
    // raw captured pointer is the titler's pattern, never dereferenced
    // unguarded.
    explicit MessageSessionTool(const plugins::ServiceRegistry* services)
        : services_(services) {
        spec_.name = "message_session";
        spec_.definition.name = spec_.name;
        // The result reports delivery only, so the description carries what
        // the model cannot see from here: how the message arrives, that no
        // reply is automatic, and when a delivered message is not acted on.
        spec_.definition.description =
            "Send a message to another live session on this server: the session that launched "
            "you, one you launched, or any live session {tool:search_sessions} lists. The result says whether "
            "it was delivered and, if not, why. The recipient reads it between its model rounds as <signal "
            "source=\"sessions\" from=\"<your id>\">; an idle session wakes for it unless the "
            "user paused it. No "
            "reply is automatic: one comes back to you the same way, as a separate message, "
            "if the recipient sends it.";
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"target_session",
               {{"type", "string"},
                {"description", "The recipient's session id, or \"parent\" for the session "
                                "that launched you. A non-blocking spawn's result names its "
                                "child's id; {tool:search_sessions} finds other sessions' ids."}}},
              {"content",
               {{"type", "string"},
                {"description", "The message body. Written as from one agent to another: "
                                "say what happened and what, if anything, the recipient "
                                "should do about it. Each < and & reaches the recipient as "
                                "&lt; and &amp;."}}}}},
            {"required", nlohmann::json::array({"target_session", "content"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    const tools::ToolSpec& spec() const override { return spec_; }

    // The prompt is the operator's only view of the call (the input itself is
    // not sent), and approving it lands text in another session's context:
    // the base disclosure -- the tool name alone -- asked for approval of a
    // blank. Recipient and content, each folded onto one line (a newline
    // could forge lines in the dialog, a control character drive the
    // terminal) and capped: both are the model's.
    tools::PermissionDisclosure Disclose(const nlohmann::json& input,
                                         const tools::ToolContext& ctx) const override {
        (void)ctx;
        const auto field = [&input](const char* key) {
            const auto it = input.is_object() ? input.find(key) : input.end();
            std::string text =
                it != input.end() && it->is_string() ? it->get<std::string>() : std::string();
            // Every control character, not only line breaks: an ESC could
            // drive the operator's terminal.
            for (char& c : text) {
                if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = ' ';
            }
            if (common::CountCodePoints(text) > agent::kPermissionPreviewChars) {
                text = common::TruncateCodePoints(text, agent::kPermissionPreviewChars) + "...";
            }
            return text;
        };
        const std::string target = field("target_session");
        const std::string content = field("content");
        tools::PermissionDisclosure disclosure;
        disclosure.summary = "message " + (target.empty() ? std::string("<no target>") : target) +
                             ": " + content;
        disclosure.complete = true;
        return disclosure;
    }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        const auto& object = input.is_object() ? input : nlohmann::json::object();
        const auto target_it = object.find("target_session");
        const auto content_it = object.find("content");
        if (target_it == object.end() || !target_it->is_string() ||
            target_it->get<std::string>().empty()) {
            return Error("message_session needs a non-empty 'target_session' session id");
        }
        if (content_it == object.end() || !content_it->is_string() ||
            content_it->get<std::string>().empty()) {
            return Error("message_session needs non-empty 'content'");
        }
        std::string target = target_it->get<std::string>();
        const std::string content = content_it->get<std::string>();
        if (target == kParentTarget) {
            auto* support = FindSessionSupport(services_);
            if (support == nullptr) {
                return Error("message_session could not look up this session's parent: the "
                             "host cannot list sessions");
            }
            const auto self = FindLive(*support, ctx.session_id);
            if (!self) {
                return Error("message_session could not look up this session's parent: this "
                             "session is not among the live ones");
            }
            if (self->launched_by_session_id.empty()) {
                return Error("this session has no parent: no session launched it");
            }
            target = self->launched_by_session_id;
        }

        if (services_ == nullptr) {
            return Error("message_session is not available: this host offers no services");
        }
        auto* signal_service =
            static_cast<agent::SignalService*>(services_->Find(agent::kSignalServiceName));
        if (signal_service == nullptr) {
            return Error("message_session is not available: this host does not deliver "
                         "messages between sessions");
        }

        const agent::SignalDelivery delivery =
            signal_service->DeliverInternal(ctx.session_id, target, content);
        // Honest outcomes, not optimism: the sender is in-process and can
        // react to a miss -- unlike an external channel, whose drops are
        // silent by design.
        switch (delivery) {
            case agent::SignalDelivery::kDelivered:
                return tools::ToolResult{false, "delivered to session " + target};
            case agent::SignalDelivery::kNoSubscriber:
                return tools::ToolResult{
                    false, "NOT delivered: session " + target +
                               " does not exist, is not running, or does not accept messages"};
            case agent::SignalDelivery::kInvalid:
                // The router refuses for: empty sender/target/content, or
                // self-address. This tool has already validated its own
                // inputs (non-empty target and content), so the reachable
                // causes here are an empty CALLER id or self-address -- the
                // old fallback message ("needs a target and content")
                // described inputs this tool had already checked.
                return target == ctx.session_id
                           ? Error("message_session cannot target the calling session "
                                   "itself; a signal to your own id is refused")
                           : Error("message_session could not identify the calling session "
                                   "(empty caller id) -- the signal was refused");
            case agent::SignalDelivery::kDropped:
                // The recipient's queue refused it: it is terminating, or it
                // already holds as many undelivered messages as it takes.
                return Error("session " + target +
                             " did not accept the message: it is terminating or has too many "
                             "messages waiting; it was not delivered");
        }
        return Error("message_session: unknown delivery outcome");
    }

private:
    tools::ToolSpec spec_;
    const plugins::ServiceRegistry* services_;
};

}  // namespace

std::unique_ptr<tools::Tool> MakeMessageSessionTool(
    const plugins::ServiceRegistry* services) {
    return std::make_unique<MessageSessionTool>(services);
}

}  // namespace minimal::signals_message
