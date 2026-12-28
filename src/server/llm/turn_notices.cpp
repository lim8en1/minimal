#include "minimal/llm/turn_notices.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace minimal::llm {

std::string TaskResultOpening(const std::string& tool_use_id) {
    return std::string(common::kTaskResultTag) + " tool_use_id=\"" + tool_use_id + "\"";
}

llm::Message MakeTaskResultMessage(const std::string& tool_use_id, bool is_error,
                                   const std::string& text) {
    std::string body = TaskResultOpening(tool_use_id) + " status=\"" +
                       (is_error ? "error" : "ok") + "\">\n" + text + "\n</task-result>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

llm::Message MakeFinalRoundMessage(bool through_tool, std::string_view ending_tools,
                                   bool set_form) {
    std::string body = std::string(common::kFinalRoundTag);
    body += "\nThis turn's tool-round budget is used up: this is its last round";
    if (through_tool) {
        if (!ending_tools.empty()) {
            body += ", and only a call to " + std::string(ending_tools) + " runs in it";
        }
        body += ". Give your final answer now, through the tool that submits it, from what you "
                "already have; where its schema has room for what you did not get to or could "
                "not verify, say so there. Never invent a value to fill it: if what you have "
                "cannot honestly fill the schema, report that the task could not be finished "
                "through the tool for it, if you have one.\n";
    } else {
        body += ending_tools.empty()
                    ? ", and no tool call runs in it"
                    : ", and no tool call runs in it but one to " + std::string(ending_tools);
        if (set_form) {
            body += ". Reply now with the task's result alone, in the form your instructions set "
                    "for it, from what you already have. Where that form has room for what you "
                    "did not get to or could not verify, say so there; never invent a value to "
                    "fill it. If what you have cannot honestly fill it, ";
            body += ending_tools.empty()
                        ? "reply in the form your instructions give for a failure, if they give "
                          "one.\n"
                        : "call " + std::string(ending_tools) + " to say why.\n";
        } else {
            body += ". Write your final answer now from what you already have -- what you "
                    "found, what you did not get to, and what is unverified. A partial answer "
                    "is a valid result; an empty one is not.\n";
        }
    }
    body += "</final-round>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

llm::Message MakeResultRoundMessage() {
    std::string body =
        std::string(common::kFinalRoundTag) +
        "\nYour reply above is not the task's result in the form your instructions set for "
        "it. Tools are disabled for this last reply: write the result alone now, in that "
        "form, from what you already have. Never invent a value to fill it: if the task's "
        "input does not support a valid result, reply in the form your instructions give "
        "for a failure, if they give one.\n</final-round>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

llm::Message MakeTurnEndReminderMessage() {
    std::string body =
        std::string(common::kTurnEndTag) +
        "\nThis turn ends only through a tool call, and your reply made none. Make the call "
        "that ends it now: deliver your result through the tool that submits it. If the "
        "task cannot be done, report that through the tool for it, if you have one. Your "
        "reply above is not the result.\n</turn-end>";
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

}  // namespace minimal::llm
