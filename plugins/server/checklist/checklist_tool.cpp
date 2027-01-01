#include "checklist_tool.hpp"
#include "policy.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/common/utf8.hpp"
#include "minimal/tools/arguments.hpp"

namespace minimal::checklist {
namespace {

// JSON Schema's integer: a number with no fractional part, 1.0 included.
// Run and Summary read an id the same way.
bool IsIntegral(const nlohmann::json& value) {
    if (value.is_number_integer()) return true;
    if (!value.is_number_float()) return false;
    const double number = value.get<double>();
    return std::isfinite(number) && std::trunc(number) == number;
}

// Shared by checklist_set and checklist_update so the two enforcement
// points can't silently diverge.

tools::ToolResult Error(const std::string& message) {
    return tools::ToolResult{true, message};
}

const nlohmann::json& RequireObject(const nlohmann::json& input) {
    static const nlohmann::json empty = nlohmann::json::object();
    return input.is_object() ? input : empty;
}

// "" when `text` is an acceptable item text, else the error to return. One
// line per item: a newline would break both the model's markdown list and the
// client panel's one-row-per-item layout.
// `tool` prefixes the error: the tool the model called.
std::string TextError(const std::string& tool, const std::string& text) {
    if (text.empty()) return tool + ": item text must not be empty";
    if (text.size() > kMaxItemTextBytes) {
        return tool + ": item text is capped at " + std::to_string(kMaxItemTextBytes) + " bytes";
    }
    if (text.find_first_of("\r\n") != std::string::npos) {
        return tool + ": item text must be a single line";
    }
    return {};
}

// An optional "status" field of `object`: `status` stays nullopt when the
// field is absent; `error` is non-empty when it is present but invalid.
struct StatusField {
    std::optional<ItemStatus> status;
    std::string error;
};

StatusField ReadStatus(const std::string& tool, const nlohmann::json& object) {
    StatusField field;
    if (!object.contains("status")) return field;
    if (!object.at("status").is_string()) {
        field.error = tool + ": 'status' must be a string";
        return field;
    }
    const auto name = object.at("status").get<std::string>();
    field.status = ParseStatus(name);
    if (!field.status) {
        field.error = tool + ": unknown status \"" + name +
                      "\" (expected pending, in_progress or completed)";
    }
    return field;
}

nlohmann::json StatusEnum() { return {"pending", "in_progress", "completed"}; }

// What every successful call returns, said once in each description.
constexpr char kReturnsList[] =
    "Returns the whole list, one numbered line per item (the number is the item's id), and a "
    "done count, or says the list is empty; a failure returns only the error.";

// The three tools share the store, the push hub and the reply. Each is one
// operation with a fixed schema: set replaces, update edits one item, view
// reads.
class ChecklistToolBase : public tools::Tool {
public:
    ChecklistToolBase(std::shared_ptr<ChecklistStore> store, ChecklistHub* hub)
        : store_(std::move(store)), hub_(hub) {}

    const tools::ToolSpec& spec() const override { return spec_; }

    // An update is a Load -> modify -> Save over the session's one row, and a
    // round that carries a set and an update must apply them in the order
    // the model wrote them. Sequential dispatch gives both (tool.hpp):
    // same-session calls run one at a time in assistant-block order.
    // Different sessions write different keys, and the RPC path only reads.
    bool parallel_safe() const override { return false; }

    tools::ToolResult execute(const nlohmann::json& input, tools::ToolContext& ctx) override {
        if (ctx.session_id.empty()) {
            return Error(spec_.name + ": no session to store the list under");
        }
        try {
            return Run(RequireObject(input), ctx);
        } catch (const std::exception& error) {
            // Storage I/O and decode failures surface as error results, the
            // same way every tool failure does -- never out of execute().
            return Error(ChecklistError(error.what()));
        }
    }

protected:
    virtual tools::ToolResult Run(const nlohmann::json& body, const tools::ToolContext& ctx) = 0;

    // A stored row that fails to decode names the way out: checklist_set
    // never reads the old row, so it replaces a corrupt one.
    std::vector<Item> Current(const tools::ToolContext& ctx) const {
        try {
            return store_->Load(ctx.session_id);
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string(error.what()) +
                                     ctx.ResolveToolReferences(
                                         " ({tool:checklist_set} replaces the list)"));
        }
    }

    tools::ToolResult Save(const tools::ToolContext& ctx, const std::vector<Item>& items) {
        store_->Save(ctx.session_id, items);
        if (hub_ != nullptr) hub_->MarkDirty(ctx.session_id);
        return Reply(items);
    }

    tools::ToolResult Reply(const std::vector<Item>& items) const {
        return tools::ToolResult{false, RenderMarkdown(items), nlohmann::json{{"kind", "markdown"}}};
    }

    tools::ToolSpec spec_;
    std::shared_ptr<ChecklistStore> store_;
    ChecklistHub* hub_;
};

class ChecklistSetTool final : public ChecklistToolBase {
public:
    ChecklistSetTool(std::shared_ptr<ChecklistStore> store, ChecklistHub* hub)
        : ChecklistToolBase(std::move(store), hub) {
        spec_.name = kSetToolName;
        spec_.definition.name = spec_.name;
        // No status for dropped or blocked work: without the rule below the
        // model marked such items completed to look done.
        spec_.definition.description =
            std::string("Replace this session's task checklist. Track multi-step work: write "
                        "the full list up front, then mark each item in_progress before "
                        "starting it and completed as soon as it finishes (one item at a time: "
                        "{tool:checklist_update}). Never mark completed what was not done: if an "
                        "item is dropped or blocked, rewrite its text to say so (e.g. 'BLOCKED: "
                        "needs API key') and set its status to pending. The user sees the list "
                        "too, so write each item so they can follow it. ") +
            kReturnsList;
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"items",
               {{"type", "array"},
                {"maxItems", kMaxItems},
                {"description", "The whole list in execution order, numbered from 1; [] clears "
                                "it."},
                {"items",
                 {{"type", "object"},
                  {"properties",
                   {{"text",
                     {{"type", "string"}, {"description", "What has to happen: one non-empty line"}}},
                    {"status", {{"type", "string"}, {"enum", StatusEnum()}}}}},
                  {"required", nlohmann::json::array({"text", "status"})}}}}}}},
            {"required", nlohmann::json::array({"items"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    std::string Summary(const nlohmann::json& input) const override {
        const auto items = input.find("items");
        const std::size_t count = items != input.end() && items->is_array() ? items->size() : 0;
        return std::to_string(count) + (count == 1 ? " item" : " items");
    }

private:
    tools::ToolResult Run(const nlohmann::json& body, const tools::ToolContext& ctx) override {
        if (!body.contains("items") || !body.at("items").is_array()) {
            return Error("checklist_set: 'items' must be an array (empty clears the list)");
        }
        const auto& entries = body.at("items");
        // The list is one KV row: without a cap, a runaway model could store
        // an unbounded blob under its own session key.
        if (entries.size() > kMaxItems) {
            return Error("checklist_set: 'items' is capped at " + std::to_string(kMaxItems) +
                         " entries");
        }

        std::vector<Item> items;
        items.reserve(entries.size());
        std::int64_t next_id = 1;
        for (const auto& entry : entries) {
            if (!entry.is_object() || !entry.contains("text") || !entry.at("text").is_string()) {
                return Error("checklist_set: every item needs a string 'text'");
            }
            // An `id` echoed from checklist_view would be dropped silently
            // while the list renumbers: said, so the model knows.
            for (const auto& [key, unused] : entry.items()) {
                if (key != "text" && key != "status") {
                    return Error("checklist_set: an item has only 'text' and 'status' (ids are "
                                 "assigned by position), not '" +
                                 common::FoldControls(key) + "'");
                }
            }
            Item item;
            item.id = next_id++;
            item.text = entry.at("text").get<std::string>();
            if (auto error = TextError(spec_.name, item.text); !error.empty()) return Error(error);
            auto status = ReadStatus(spec_.name, entry);
            if (!status.error.empty()) return Error(status.error);
            if (!status.status) return Error("checklist_set: every item needs a 'status'");
            item.status = *status.status;
            items.push_back(std::move(item));
        }
        return Save(ctx, items);
    }
};

class ChecklistUpdateTool final : public ChecklistToolBase {
public:
    ChecklistUpdateTool(std::shared_ptr<ChecklistStore> store, ChecklistHub* hub)
        : ChecklistToolBase(std::move(store), hub) {
        spec_.name = kUpdateToolName;
        spec_.definition.name = spec_.name;
        spec_.definition.description =
            std::string("Change one item of this session's task checklist: its status and "
                        "text. To change only one of them, repeat the other unchanged. Never "
                        "mark completed what was not done: for a dropped or blocked item, "
                        "rewrite its text to say so (e.g. 'BLOCKED: needs API key') and set it "
                        "to pending. ") +
            kReturnsList;
        spec_.definition.input_schema = {
            {"type", "object"},
            {"properties",
             {{"id", {{"type", "integer"}, {"description", "The item's number in the list"}}},
              {"status", {{"type", "string"}, {"enum", StatusEnum()}}},
              {"text", {{"type", "string"}, {"description", "One non-empty line"}}}}},
            {"required", nlohmann::json::array({"id", "status", "text"})}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

    std::string Summary(const nlohmann::json& input) const override {
        std::string summary;
        if (const auto id = input.find("id"); id != input.end() && IsIntegral(*id)) {
            summary = "#" + std::to_string(tools::IntegerArgument(*id));
        }
        if (const auto status = input.find("status"); status != input.end() && status->is_string()) {
            summary += (summary.empty() ? "" : " ") + std::string("-> ") +
                       status->get<std::string>();
        }
        return summary;
    }

private:
    tools::ToolResult Run(const nlohmann::json& body, const tools::ToolContext& ctx) override {
        // JSON Schema's integer: 1.0 is one. Saturated, so a huge id is
        // "no item", not an exception.
        const auto* raw = body.contains("id") ? &body.at("id") : nullptr;
        const bool integral = raw != nullptr && IsIntegral(*raw);
        if (!integral) return Error("checklist_update: 'id' must be an integer item number");
        const auto id = tools::IntegerArgument(*raw);
        const auto status = ReadStatus(spec_.name, body);
        if (!status.error.empty()) return Error(status.error);
        if (!status.status) return Error("checklist_update: 'status' is required");
        if (!body.contains("text") || !body.at("text").is_string()) {
            return Error("checklist_update: 'text' must be a string");
        }
        auto text = body.at("text").get<std::string>();
        if (auto error = TextError(spec_.name, text); !error.empty()) return Error(error);

        if (!store_->available()) {
            return Error("checklist_update: plugin storage is not available in this host");
        }
        auto items = Current(ctx);
        auto item = std::find_if(items.begin(), items.end(),
                                 [id](const Item& candidate) { return candidate.id == id; });
        if (item == items.end()) {
            return Error("checklist_update: no item with id " + std::to_string(id) +
                         ctx.ResolveToolReferences(
                             " -- {tool:checklist_view} shows the current ids"));
        }
        item->status = *status.status;
        item->text = std::move(text);
        return Save(ctx, items);
    }
};

class ChecklistViewTool final : public ChecklistToolBase {
public:
    ChecklistViewTool(std::shared_ptr<ChecklistStore> store, ChecklistHub* hub)
        : ChecklistToolBase(std::move(store), hub) {
        spec_.name = kViewToolName;
        spec_.definition.name = spec_.name;
        // Nothing re-shows the list after a compaction (it is stored, not in
        // the context), so the model is told to view it.
        spec_.definition.description =
            std::string("Show this session's task checklist. The list is kept across context "
                        "compaction but not shown again: call this after a compaction. ") +
            kReturnsList;
        spec_.definition.input_schema = {{"type", "object"},
                                         {"properties", nlohmann::json::object()}};
        spec_.definition.input_schema["additionalProperties"] = false;
    }

private:
    tools::ToolResult Run(const nlohmann::json& /*body*/, const tools::ToolContext& ctx) override {
        if (!store_->available()) {
            return Error("checklist_view: plugin storage is not available in this host");
        }
        return Reply(Current(ctx));
    }
};

}  // namespace

std::vector<std::unique_ptr<tools::Tool>> MakeChecklistTools(
    const std::shared_ptr<ChecklistStore>& store, ChecklistHub* hub) {
    std::vector<std::unique_ptr<tools::Tool>> tools;
    tools.push_back(std::make_unique<ChecklistSetTool>(store, hub));
    tools.push_back(std::make_unique<ChecklistUpdateTool>(store, hub));
    tools.push_back(std::make_unique<ChecklistViewTool>(store, hub));
    return tools;
}

}  // namespace minimal::checklist
