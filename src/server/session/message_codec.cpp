#include "minimal/session/message_codec.hpp"

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace minimal::session {
namespace {

nlohmann::json TextBlockToJson(const llm::TextBlock& b) {
    return {{"type", "text"}, {"text", b.text}};
}

nlohmann::json BlockToJson(const llm::ContentBlock& block) {
    return std::visit(
        [](const auto& b) -> nlohmann::json {
            using T = std::decay_t<decltype(b)>;
            if constexpr (std::is_same_v<T, llm::TextBlock>) {
                return TextBlockToJson(b);
            } else if constexpr (std::is_same_v<T, llm::ThinkingBlock>) {
                nlohmann::json j = {{"type", "thinking"}, {"text", b.text}};
                // Who wrote it and what its platform wants back on replay,
                // stored as the provider left it. Absent when unset.
                if (!b.producer.empty()) j["producer"] = b.producer;
                if (b.provider_data) j["provider_data"] = *b.provider_data;
                return j;
            } else if constexpr (std::is_same_v<T, llm::ToolUseBlock>) {
                // input is arbitrary JSON and is preserved verbatim.
                return {{"type", "tool_use"}, {"id", b.id}, {"name", b.name}, {"input", b.input}};
            } else {  // ToolResultBlock
                // ToolResultContentBlock is variant<TextBlock> -- one
                // alternative -- so this is a plain get, not a filter. The
                // get_if that used to be here read like a guard while being
                // vacuously true, which is worse than either.
                nlohmann::json content = nlohmann::json::array();
                for (const auto& inner : b.content) {
                    content.push_back(TextBlockToJson(std::get<llm::TextBlock>(inner)));
                }
                nlohmann::json j = {{"type", "tool_result"}, {"tool_use_id", b.tool_use_id},
                                    {"content", std::move(content)}, {"is_error", b.is_error}};
                if (!b.display.is_null()) j["display"] = b.display;
                if (!b.summary.empty()) j["summary"] = b.summary;
                return j;
            }
        },
        block);
}

// Takes the DOM mutably and moves every string and json body out of it: the
// decoded message is the only copy that outlives the call, and copying would
// hold a large tool result in memory twice over until the DOM dies.
std::string TakeString(nlohmann::json& j, const char* key) {
    return std::move(j.at(key).get_ref<std::string&>());
}

llm::ContentBlock BlockFromJson(nlohmann::json& j, const std::string& ctx) {
    if (!j.is_object() || !j.contains("type") || !j.at("type").is_string()) {
        throw std::runtime_error(ctx + ": block is not an object with a string 'type'");
    }
    const std::string type = j.at("type").get<std::string>();

    if (type == "text") {
        if (!j.contains("text") || !j.at("text").is_string()) {
            throw std::runtime_error(ctx + ": text block missing string 'text'");
        }
        return llm::TextBlock{TakeString(j, "text")};
    }

    if (type == "thinking") {
        if (!j.contains("text") || !j.at("text").is_string()) {
            throw std::runtime_error(ctx + ": thinking block missing string 'text'");
        }
        llm::ThinkingBlock b;
        b.text = TakeString(j, "text");
        for (const char* key : {"producer", "provider_data"}) {
            if (j.contains(key) && !j.at(key).is_string()) {
                throw std::runtime_error(ctx + ": thinking block '" + key + "' must be a string");
            }
        }
        if (j.contains("producer")) b.producer = TakeString(j, "producer");
        if (j.contains("provider_data")) b.provider_data = TakeString(j, "provider_data");
        return b;
    }

    if (type == "tool_use") {
        llm::ToolUseBlock b;
        for (const char* key : {"id", "name"}) {
            if (!j.contains(key) || !j.at(key).is_string()) {
                throw std::runtime_error(std::string(ctx) + ": tool_use block missing string '" + key + "'");
            }
        }
        b.id = j.at("id").get<std::string>();
        b.name = j.at("name").get<std::string>();
        if (!j.contains("input")) {
            throw std::runtime_error(ctx + ": tool_use block missing 'input'");
        }
        b.input = std::move(j.at("input"));
        return b;
    }

    if (type == "tool_result") {
        if (!j.contains("tool_use_id") || !j.at("tool_use_id").is_string()) {
            throw std::runtime_error(ctx + ": tool_result block missing string 'tool_use_id'");
        }
        llm::ToolResultBlock b;
        b.tool_use_id = j.at("tool_use_id").get<std::string>();
        if (j.contains("is_error")) {
            if (!j.at("is_error").is_boolean()) {
                throw std::runtime_error(ctx + ": tool_result block 'is_error' must be a boolean");
            }
            b.is_error = j.at("is_error").get<bool>();
        }
        {
            // Present-but-not-array USED to be silently dropped (empty content,
            // no error) -- a false sibling of the is_error check just above,
            // which throws. The strict-decode contract wins: a tool result
            // whose content is the wrong shape is corruption or a writer bug,
            // and an empty result presented as success hides it. Absent is
            // the same: the encoder always writes it, `[]` when empty.
            if (!j.contains("content") || !j.at("content").is_array()) {
                throw std::runtime_error(ctx + ": tool_result block 'content' must be an array");
            }
            int i = 0;
            for (auto& inner : j.at("content")) {
                // Refused before the recursion, not after it: a corrupt row
                // nesting tool_results deeply would otherwise overflow the
                // stack before the check below could see the first one.
                if (const auto type = inner.is_object() ? inner.find("type") : inner.end();
                    type != inner.end() && *type == "tool_result") {
                    throw std::runtime_error(ctx + ": tool_result content may only hold text blocks");
                }
                llm::ContentBlock block =
                    BlockFromJson(inner, ctx + ".content[" + std::to_string(i++) + "]");
                if (auto* text = std::get_if<llm::TextBlock>(&block)) {
                    b.content.emplace_back(std::move(*text));
                } else {
                    // The C++ model is a flat variant for exactly this reason:
                    // tool results never nest tool_use/tool_result on either wire.
                    throw std::runtime_error(ctx + ": tool_result content may only hold text blocks");
                }
            }
        }
        // Lenient, unlike the fields above: display is presentation-only, and
        // a malformed payload must never cost the row (and resume) its text.
        if (j.contains("display") && j.at("display").is_object()) {
            b.display = std::move(j.at("display"));
        }
        if (j.contains("summary") && j.at("summary").is_string()) {
            b.summary = TakeString(j, "summary");
        }
        return b;
    }

    // Unknown block TYPE -- the one deliberate non-throw. A stored transcript
    // from a newer binary would otherwise brick scrollback AND resume on every
    // older binary that touches it: one unrecognized block made every row it
    // was in unreadable, which for a public release with mixed versions is an
    // upgrade hazard, not a safety property. Degrade with a marker instead:
    // the text IS the warning, visible to the client and to the model, and the
    // row survives. Wrong-typed fields above keep throwing -- those are
    // corruption or writer bugs, not novelty, and silently surviving them
    // hides real damage.
    return llm::TextBlock{"[unknown block type \"" + type + "\" — written by a newer version]"};
}

}  // namespace

nlohmann::json MessageToJson(const llm::Message& message) {
    nlohmann::json doc;
    doc["role"] = message.role == llm::Role::User ? "user" : "assistant";
    nlohmann::json content = nlohmann::json::array();
    for (const auto& block : message.content) {
        content.push_back(BlockToJson(block));
    }
    doc["content"] = std::move(content);
    return doc;
}

llm::Message JsonToMessage(nlohmann::json&& doc) {
    try {
        if (!doc.is_object()) throw std::runtime_error("message is not an object");
        if (!doc.contains("role") || !doc.at("role").is_string()) {
            throw std::runtime_error("message missing string 'role'");
        }
        llm::Role role;
        if (doc.at("role") == "user") {
            role = llm::Role::User;
        } else if (doc.at("role") == "assistant") {
            role = llm::Role::Assistant;
        } else {
            throw std::runtime_error("message has unknown role '" + doc.at("role").get<std::string>() + "'");
        }

        if (!doc.contains("content") || !doc.at("content").is_array()) {
            throw std::runtime_error("message missing array 'content'");
        }
        llm::Message message{role, {}};
        int i = 0;
        for (auto& block : doc.at("content")) {
            message.content.push_back(BlockFromJson(block, "content[" + std::to_string(i++) + "]"));
        }
        return message;
    } catch (const std::runtime_error&) {
        throw;
    } catch (const nlohmann::json::exception& e) {
        throw std::runtime_error(std::string("message decode: ") + e.what());
    }
}

}  // namespace minimal::session
