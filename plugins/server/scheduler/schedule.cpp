#include "schedule.hpp"

#include <cctype>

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
    if (!id || id->empty() || !session_id || session_id->empty() || !prompt || !cron ||
        !created || !due) {
        return std::nullopt;
    }
    return Schedule{std::move(*id), std::move(*session_id), std::move(*prompt), std::move(*cron),
                    *created, *due};
}

std::string PromptPreview(const std::string& prompt) {
    std::string line = prompt.substr(0, prompt.find('\n'));
    // Control characters would drive the terminal a listing is shown on.
    for (char& c : line) {
        if (std::iscntrl(static_cast<unsigned char>(c)) != 0) c = ' ';
    }
    if (common::CountCodePoints(line) > kListedPromptChars) {
        line = common::TruncateCodePoints(line, kListedPromptChars) + "...";
    } else if (line.size() < prompt.size()) {
        line += " ...";
    }
    return line;
}

std::string WhenLine(const Schedule& schedule) {
    const std::string when = FormatLocalMinute(schedule.due_ms);
    if (schedule.recurring()) return "next " + when + ", cron \"" + schedule.cron + "\"";
    return "at " + when + ", once";
}

}  // namespace minimal::scheduler
