#include "peek_text.hpp"

namespace minimal::peek {
namespace {

const nlohmann::json* Field(const nlohmann::json& object, const char* name) {
    if (!object.is_object()) return nullptr;
    const auto it = object.find(name);
    return it == object.end() ? nullptr : &*it;
}

std::string StringAt(const nlohmann::json& object, const char* outer, const char* inner) {
    const auto* first = Field(object, outer);
    const auto* second = first != nullptr ? Field(*first, inner) : nullptr;
    return second != nullptr && second->is_string() ? second->get<std::string>() : std::string();
}

}  // namespace

std::vector<std::string> TextFormatter::Flush() {
    if (partial_.empty()) return {};
    std::vector<std::string> out{partial_ + "\n"};
    partial_.clear();
    return out;
}

std::vector<std::string> TextFormatter::Feed(const nlohmann::json& event) {
    std::vector<std::string> out;
    const auto note = [&](const std::string& line) {
        auto held = Flush();
        out.insert(out.end(), held.begin(), held.end());
        out.push_back(line + "\n");
    };

    if (const auto* stream = Field(event, "stream_event")) {
        const std::string text = StringAt(*stream, "text_delta", "text");
        partial_ += text;
        for (auto newline = partial_.find('\n'); newline != std::string::npos;
             newline = partial_.find('\n')) {
            out.push_back(partial_.substr(0, newline + 1));
            partial_.erase(0, newline + 1);
        }
    } else if (Field(event, "resync_required") != nullptr) {
        note(StringAt(event, "resync_required", "reason") == "late_attach"
                 ? "[joined mid-run: earlier output is in the transcript]"
                 : "[events dropped: missing output is in the transcript]");
    } else if (Field(event, "subagent_started") != nullptr) {
        note("[subagent " + StringAt(event, "subagent_started", "child_session_id") +
             " started]");
    } else if (Field(event, "error") != nullptr) {
        note("error: " + StringAt(event, "error", "message"));
    } else if (Field(event, "turn_completed") != nullptr ||
               Field(event, "session_ended") != nullptr) {
        auto held = Flush();
        out.insert(out.end(), held.begin(), held.end());
    }
    return out;
}

}  // namespace minimal::peek
