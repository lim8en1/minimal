#include "minimal/llm/turn_notices.hpp"

#include <string>
#include <string_view>
#include <utility>

namespace minimal::llm {
namespace {

// Whether `text` at `at` names one of the notice frames, in any ASCII
// letter case (folded by hand: a locale's tolower is not ASCII's).
bool NoticeTagAt(std::string_view text, std::size_t at) {
    for (std::string_view tag : {common::kTaskResultTag, common::kFinalRoundTag,
                                 common::kTurnEndTag}) {
        const std::string_view name = tag.substr(1, tag.find_first_of(" >", 1) - 1);
        if (text.size() - at < name.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < name.size() && same; ++i) {
            char c = text[at + i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            same = c == name[i];
        }
        // A whole tag name, as IsServerNoticeText reads one: "<task-results>"
        // is other markup, left as written.
        if (same) {
            const std::size_t after = at + name.size();
            if (after == text.size()) return true;
            const char next = text[after];
            if (next == '>' || next == '/' || next == ' ' || next == '\t' || next == '\n' ||
                next == '\r') {
                return true;
            }
        }
    }
    return false;
}

// A result's text with every notice frame's '<' escaped: a tool's output
// closing the frame early, or opening a fake <final-round>, must not read
// to the model as the harness's. Only those tags, as RenderContextSection
// escapes only its own: the rest is output the model reads as written.
void AppendEscapedBody(std::string& out, std::string_view text) {
    std::size_t copied = 0;
    for (std::size_t at = text.find('<'); at != std::string_view::npos;
         at = text.find('<', at + 1)) {
        const std::size_t name = at + 1 + (at + 1 < text.size() && text[at + 1] == '/' ? 1 : 0);
        if (!NoticeTagAt(text, name)) continue;
        out += text.substr(copied, at - copied);
        out += "&lt;";
        copied = at + 1;
    }
    out += text.substr(copied);
}

}  // namespace

std::string TaskResultOpening(const std::string& tool_use_id) {
    // The id is the provider's: escaped, so a quote in it can neither end the
    // attribute early nor let one id's opening prefix-match another's
    // (`x` and `x"`). Escaped, not dropped: two ids never fold into one.
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(common::kTaskResultTag);
    out += " tool_use_id=\"";
    for (const char c : tool_use_id) {
        const auto byte = static_cast<unsigned char>(c);
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default:
                // NOLINTNEXTLINE(readability-magic-numbers) -- C0 and DEL
                if (byte < 0x20 || byte == 0x7f) {
                    out += "&#x";
                    out += kHex[byte >> 4];   // NOLINT(readability-magic-numbers) -- a nibble
                    out += kHex[byte & 0xf];  // NOLINT(readability-magic-numbers) -- a nibble
                    out += ';';
                } else {
                    out += c;
                }
        }
    }
    out += '"';
    return out;
}

llm::Message MakeTaskResultMessage(const std::string& tool_use_id, bool is_error,
                                   const std::string& text) {
    // Appended into one reserved buffer: a result can be a megabyte, and an
    // operator+ chain copied it into a temporary per step.
    constexpr std::string_view kClosing = "\n</task-result>";
    std::string body = TaskResultOpening(tool_use_id);
    const std::string_view status = is_error ? " status=\"error\">\n" : " status=\"ok\">\n";
    body.reserve(body.size() + status.size() + text.size() + kClosing.size());
    body += status;
    AppendEscapedBody(body, text);
    body += kClosing;
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(body)}}};
}

llm::Message MakeFinalRoundMessage(bool through_tool, std::string_view ending_tools) {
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
        body += ". Write your final answer now from what you already have -- what you "
                "found, what you did not get to, and what is unverified. A partial answer "
                "is a valid result; an empty one is not.\n";
    }
    body += "</final-round>";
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
