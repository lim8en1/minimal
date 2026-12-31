#include "schedule_store.hpp"

#include <charconv>

#include "minimal/plugins/plugin_storage.hpp"

namespace minimal::scheduler {

namespace {

constexpr const char* kNamespace = "scheduler";
constexpr const char* kSchedulePrefix = "schedule/";
constexpr const char* kNextIdKey = "next_id";

std::string KeyOf(const std::string& id) { return kSchedulePrefix + id; }

}  // namespace

ScheduleStore::Loaded ScheduleStore::Load(common::Logger& logger) {
    Loaded loaded;
    if (storage_ == nullptr) return loaded;
    if (const auto next = storage_->Get(kNamespace, kNextIdKey)) {
        std::uint64_t value = 0;
        const auto [ptr, ec] = std::from_chars(next->data(), next->data() + next->size(), value);
        if (ec == std::errc() && ptr == next->data() + next->size() && value > 0) {
            loaded.next_id = value;
        }
    }
    for (const auto& key : storage_->Keys(kNamespace, kSchedulePrefix)) {
        const auto value = storage_->Get(kNamespace, key);
        std::optional<Schedule> schedule;
        if (value) {
            const auto json = nlohmann::json::parse(*value, nullptr, /*allow_exceptions=*/false);
            schedule = ScheduleFromJson(json);
        }
        if (!schedule || KeyOf(schedule->id) != key) {
            logger.warn("scheduler: dropping stored record '{}': not a schedule", key);
            storage_->Delete(kNamespace, key);
            continue;
        }
        loaded.schedules.push_back(std::move(*schedule));
    }
    return loaded;
}

void ScheduleStore::Put(const Schedule& schedule) {
    if (storage_ == nullptr) return;
    storage_->Set(kNamespace, KeyOf(schedule.id), ToJson(schedule).dump());
}

void ScheduleStore::Remove(const std::string& id) {
    if (storage_ == nullptr) return;
    storage_->Delete(kNamespace, KeyOf(id));
}

void ScheduleStore::SetNextId(std::uint64_t next_id) {
    if (storage_ == nullptr) return;
    storage_->Set(kNamespace, kNextIdKey, std::to_string(next_id));
}

}  // namespace minimal::scheduler
