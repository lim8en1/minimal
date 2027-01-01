#include "schedule.hpp"


#include "minimal/common/utf8.hpp"
#include "local_time.hpp"
#include "policy.hpp"

namespace minimal::scheduler {

nlohmann::json ToJson(const Schedule& schedule) {
    return {{"id", schedule.id},
            {"session_id", schedule.session_id},
            {"prompt", schedule.prompt},
            {"cron", schedule.cron},
            {"created_ms", schedule.created_ms},
            {"due_ms", schedule.due_ms}};
}

std::optional<Schedule> ScheduleFromJson(const nlohmann::json& json) {
    if (!json.is_object()) return std::nullopt;
    const auto text = [&json](const char* key) -> std::optional<std::string> {
        const auto it = json.find(key);
        if (it == json.end() || !it->is_string()) return std::nullopt;
        return it->get<std::string>();
    };
    const auto number = [&json](const char* key) -> std::optional<std::int64_t> {
        const auto it = json.find(key);
        if (it == json.end() || !it->is_number_integer()) return std::nullopt;
        return it->get<std::int64_t>();
    };
    auto id = text("id");
    auto session_id = text("session_id");
    auto prompt = text("prompt");
    auto cron = text("cron");
    const auto created = number("created_ms");
    const auto due = number("due_ms");
    if (!id || id->empty() || !session_id || session_id->empty() || !prompt || prompt->empty() ||
        !cron ||
        !created || !due) {
        return std::nullopt;
    }
    return Schedule{std::move(*id), std::move(*session_id), std::move(*prompt), std::move(*cron),
                    *created, *due};
}

std::string PromptPreview(const std::string& prompt) {
    const auto newline = prompt.find('\n');
    // Control characters (C1 included) would drive the terminal a listing is
    // shown on, and ill-formed UTF-8 would break the reply carrying it.
    std::string line = common::FoldControls(prompt.substr(0, newline));
    // More follows: further lines with something on them.
    const bool more = newline != std::string::npos &&
                      prompt.find_first_not_of(" \t\r\n", newline) != std::string::npos;
    if (common::CountCodePoints(line) > kListedPromptChars) {
        line = common::TruncateCodePoints(line, kListedPromptChars) + "...";
    } else if (more) {
        line += line.empty() ? "..." : " ...";
    }
    return line;
}

std::string WhenLine(const Schedule& schedule) {
    const std::string when = FormatLocalMinute(schedule.due_ms);
    // The cron text as the model or person wrote it, on one line: any
    // whitespace separates its fields, a newline included.
    if (schedule.recurring()) {
        return "next " + when + ", cron \"" + common::FoldControls(schedule.cron) + "\"";
    }
    return "at " + when + ", once";
}

}  // namespace minimal::scheduler
