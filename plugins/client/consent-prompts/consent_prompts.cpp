#include "consent_prompts.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include "consent_modals.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client::consent_prompts {

namespace {

using nlohmann::json;

// The array at `key` (none when absent). A field of another type is a
// malformed payload, refused: value() hands it back as it is, and iterating a
// string or an object yields options or grants core never sent.
const json& ArrayAt(const json& object, const char* key) {
    static const json kNone = json::array();
    const auto it = object.find(key);
    if (it == object.end()) return kNone;
    if (!it->is_array()) throw std::invalid_argument(std::string(key) + " is not an array");
    return *it;
}

PendingPermission ParsePermission(const json& payload) {
    if (!payload.is_object()) throw std::invalid_argument("permission payload is not an object");
    PendingPermission request;
    request.tool_name = payload.value("tool_name", "");
    request.plugin = payload.value("plugin", "");
    request.summary = payload.value("summary", "");
    request.complete = payload.value("complete", false);
    request.reason = payload.value("reason", "");
    request.preview = payload.value("preview", "");
    for (const auto& grant : ArrayAt(payload, "grants")) {
        v1::GrantOffer offer;
        offer.set_key(grant.value("key", ""));
        offer.set_label(grant.value("label", ""));
        request.grants.push_back(std::move(offer));
    }
    return request;
}

plugins::PromptOrigin ParseOrigin(const json& origin) {
    plugins::PromptOrigin out;
    if (!origin.is_object()) return out;
    out.session_id = origin.value("session_id", "");
    out.elsewhere = origin.value("elsewhere", false);
    const auto path = origin.find("path");
    if (path == origin.end() || !path->is_array()) return out;   // display only: no path shown
    for (const auto& crumb : *path) {
        if (!crumb.is_object()) continue;
        out.path.push_back({crumb.value("session_id", ""), crumb.value("title", "")});
    }
    return out;
}

std::vector<BatchItem> ParseBatch(const json& payload) {
    if (!payload.is_object()) throw std::invalid_argument("permission_batch payload is not an object");
    const auto list = payload.find("items");
    if (list == payload.end() || !list->is_array() || list->empty()) {
        throw std::invalid_argument("permission_batch payload has no items list");
    }
    std::vector<BatchItem> items;
    for (const auto& entry : *list) {
        BatchItem item;
        item.request = ParsePermission(entry);
        // The item's id in the batch (unique in the unit): what its answer
        // names. An item it cannot answer is a malformed payload -- refused
        // whole, so core answers every item no rather than leave one parked.
        item.request.request_id = entry.value("id", "");
        if (item.request.request_id.empty()) {
            throw std::invalid_argument("permission_batch item without an id");
        }
        item.asker = entry.value("asker", "");
        item.origin = ParseOrigin(entry.value("origin", json::object()));
        items.push_back(std::move(item));
    }
    return items;
}

PendingConfirmation ParseConfirmation(const json& payload) {
    if (!payload.is_object()) throw std::invalid_argument("confirmation payload is not an object");
    PendingConfirmation request;
    request.kind = payload.value("kind", "");
    request.title = payload.value("title", "");
    request.detail = payload.value("detail", "");
    for (const auto& option : ArrayAt(payload, "options")) {
        if (option.is_string()) request.options.push_back(option.get<std::string>());
    }
    // No option is no answer: the modal would wait forever, and the asker
    // with it. Refused, core answers it do-not-proceed.
    if (request.options.empty()) throw std::invalid_argument("confirmation payload has no options");
    // Only an offered option can be the safe one: Escape answers with it.
    const auto safe = payload.find("safe_option");
    if (safe != payload.end() && safe->is_string() &&
        std::find(request.options.begin(), request.options.end(), safe->get<std::string>()) !=
            request.options.end()) {
        request.safe_option = safe->get<std::string>();
    }
    return request;
}

class PermissionRenderer final : public plugins::PromptRenderer {
public:
    PermissionRenderer(const plugins::WidgetKit* widgets, std::shared_ptr<const KeyTiming> timing)
        : widgets_(widgets), timing_(std::move(timing)) {}
    std::string_view kind() const override { return "permission"; }
    ftxui::Component Make(const plugins::PromptView& prompt, const Theme& theme,
                          std::function<void(plugins::PromptReply)> on_reply) const override {
        const PendingPermission request = ParsePermission(prompt.payload);
        // One object shared by the modal (its checkboxes) and the answer.
        const auto toggles = std::make_shared<GrantToggles>();
        return MakePermissionModal(
            request, *toggles, *widgets_, theme,
            [on_reply = std::move(on_reply), toggles, request](PermissionVerdict verdict) {
                static constexpr const char* kDecisions[] = {"allow", "deny", "deny_with_message",
                                                             "deny_and_stop"};
                json answer = {{"decision", kDecisions[static_cast<int>(verdict.choice)]}};
                // Grants ride only an allow, and only what was offered.
                if (verdict.choice == PermissionChoice::Allow) {
                    answer["granted_keys"] = toggles->GrantedKeys(request);
                }
                if (verdict.choice == PermissionChoice::DenyWithMessage) {
                    answer["message"] = std::move(verdict.message);
                }
                on_reply({v1::PROMPT_OUTCOME_ANSWERED, std::move(answer)});
            },
            std::string(prompt.asker), prompt.origin, timing_);
    }

private:
    const plugins::WidgetKit* widgets_;
    std::shared_ptr<const KeyTiming> timing_;
};

class PermissionBatchRenderer final : public plugins::PromptRenderer {
public:
    PermissionBatchRenderer(const plugins::WidgetKit* widgets, const plugins::ActionKeys* keys,
                            std::shared_ptr<const KeyTiming> timing)
        : widgets_(widgets), keys_(keys), timing_(std::move(timing)) {}
    std::string_view kind() const override { return "permission_batch"; }
    std::vector<plugins::DeclaredAction> Actions() const override { return BatchActions(); }
    ftxui::Component Make(const plugins::PromptView& prompt, const Theme& theme,
                          std::function<void(plugins::PromptReply)> on_reply) const override {
        auto items = ParseBatch(prompt.payload);
        // The list this one follows: one another of its items was in (an
        // item's id is its session/request key, so one tab's list never
        // finds another's). Its ticks carry either way. `engaged`: core says
        // the user was working in it up to now, so its cursor, arming and
        // typing carry too; not after a single prompt showed since (an
        // opened item, one left alone, another kind of question), where the
        // user's keys went to that prompt.
        const auto engaged_at = prompt.payload.find("engaged");
        const bool engaged = engaged_at != prompt.payload.end() && engaged_at->is_boolean() &&
                             engaged_at->get<bool>();
        std::shared_ptr<BatchCarry> from;
        for (std::size_t i = 0; from == nullptr && i < items.size(); ++i) {
            if (const auto at = carries_.find(items[i].request.request_id); at != carries_.end()) {
                from = at->second.lock();
            }
        }
        if (from != nullptr && !engaged) {
            auto ticks = std::make_shared<BatchCarry>();
            ticks->ticked = from->ticked;
            from = std::move(ticks);
        }
        const auto carry = std::make_shared<BatchCarry>();
        for (const auto& item : items) carries_[item.request.request_id] = carry;
        // A list no longer held (answered, closed, replaced) leaves nothing.
        std::erase_if(carries_, [](const auto& entry) { return entry.second.expired(); });
        return MakePermissionBatchModal(
            std::move(items), keys_, *widgets_, theme,
            [on_reply = std::move(on_reply)](BatchReply reply) {
                if (!reply.open.empty()) {
                    on_reply({v1::PROMPT_OUTCOME_ANSWERED, json{{"open", reply.open}}});
                    return;
                }
                json answers = json::array();
                for (auto& answer : reply.answers) {
                    json item = {{"id", answer.id},
                                 {"decision", answer.allow ? "allow" : "deny"}};
                    // Grants ride only an allow, and only what was offered.
                    if (answer.allow) item["granted_keys"] = std::move(answer.granted_keys);
                    answers.push_back(std::move(item));
                }
                on_reply({v1::PROMPT_OUTCOME_ANSWERED, json{{"answers", std::move(answers)}}});
            },
            carry, from.get(), timing_);
    }

private:
    const plugins::WidgetKit* widgets_;
    const plugins::ActionKeys* keys_;
    std::shared_ptr<const KeyTiming> timing_;
    // Each listed item's list, by item id, held weakly: the list (its
    // component) owns its carry. Make is the UI thread's, like every key the
    // list takes.
    mutable std::map<std::string, std::weak_ptr<BatchCarry>> carries_;
};

class ConfirmationRenderer final : public plugins::PromptRenderer {
public:
    ConfirmationRenderer(const plugins::WidgetKit* widgets, std::shared_ptr<const KeyTiming> timing)
        : widgets_(widgets), timing_(std::move(timing)) {}
    std::string_view kind() const override { return "confirmation"; }
    ftxui::Component Make(const plugins::PromptView& prompt, const Theme& theme,
                          std::function<void(plugins::PromptReply)> on_reply) const override {
        return MakeConfirmationModal(
            ParseConfirmation(prompt.payload), *widgets_, theme,
            [on_reply = std::move(on_reply)](std::string chosen) {
                on_reply({v1::PROMPT_OUTCOME_ANSWERED, json{{"chosen", std::move(chosen)}}});
            },
            std::string(prompt.asker), prompt.origin, timing_);
    }

private:
    const plugins::WidgetKit* widgets_;
    std::shared_ptr<const KeyTiming> timing_;
};

}  // namespace

std::vector<std::unique_ptr<plugins::PromptRenderer>> MakeRenderers(
    const plugins::WidgetKit* widgets, const plugins::ActionKeys* keys,
    std::shared_ptr<const KeyTiming> timing) {
    std::vector<std::unique_ptr<plugins::PromptRenderer>> out;
    out.push_back(std::make_unique<PermissionRenderer>(widgets, timing));
    out.push_back(std::make_unique<PermissionBatchRenderer>(widgets, keys, timing));
    out.push_back(std::make_unique<ConfirmationRenderer>(widgets, std::move(timing)));
    return out;
}

std::shared_ptr<const KeyTiming> HostTiming(const ConsentConfig& config, plugins::HostUi* ui) {
    auto timing = std::make_shared<KeyTiming>();
    timing->quiet = config.typing_guard;
    if (ui != nullptr) {
        timing->last_key = [ui] { return ui->LastKeyAt(); };
        timing->redraw_after = [ui](std::chrono::milliseconds delay) {
            ui->RequestRedrawAfter(delay);
        };
    }
    return timing;
}

}  // namespace minimal::client::consent_prompts
