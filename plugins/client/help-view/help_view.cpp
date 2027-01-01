#include "help_view.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <tuple>
#include <utility>

#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/rebuilding.hpp"
#include "policy.hpp"

namespace minimal::help_view {

std::vector<client::MenuRow> BuildKeymapRows(const std::vector<plugins::KeyBindingInfo>& bindings,
                                             const std::string& filter) {
    const std::string needle = client::ToLower(filter);
    // Pointers to the matches: a keystroke in the filter copied every binding.
    // The key column is as wide as every binding's, matched or not: measured
    // on the matches, the descriptions moved with each keystroke.
    std::vector<const plugins::KeyBindingInfo*> shown;
    std::size_t key_width = 0;
    for (const auto& binding : bindings) {
        key_width = std::max(key_width, client::Utf8ColumnWidth(binding.key));
        if (client::MatchesFilter(needle, {binding.id, binding.key, binding.description})) {
            shown.push_back(&binding);
        }
    }
    // Group by group, each once: groups in the order of their first entry,
    // entries by `order` within. Core's orders happen to be group-major, but
    // the contract is `order` within its group -- sorted by it alone, a
    // host that follows the contract interleaved the groups and repeated
    // their headers.
    std::map<std::string, int> group_first;
    for (const auto* binding : shown) {
        const auto [at, inserted] = group_first.emplace(binding->group, binding->order);
        if (!inserted) at->second = std::min(at->second, binding->order);
    }
    std::sort(shown.begin(), shown.end(), [&group_first](const auto* a, const auto* b) {
        return std::tie(group_first.at(a->group), a->group, a->order, a->id) <
               std::tie(group_first.at(b->group), b->group, b->order, b->id);
    });
    key_width = std::min(key_width, kKeyColumnCap);

    std::vector<client::MenuRow> rows;
    const std::string* group = nullptr;
    for (const auto* binding : shown) {
        if (group == nullptr || *group != binding->group) {
            group = &binding->group;
            // One space in from the frame; the menu indents the rows under it.
            rows.push_back({" " + binding->group, "", /*header=*/true});
        }
        std::string key = client::TruncateUtf8Columns(binding->key, key_width);
        key += std::string(key_width - std::min(key_width, client::Utf8ColumnWidth(key)), ' ');
        rows.push_back({key + "  " + binding->description, binding->id, /*header=*/false});
    }
    return rows;
}

std::vector<client::MenuRow> BuildCommandRows(const std::vector<client::CommandCatalogEntry>& entries,
                                              const std::string& filter) {
    const std::string needle = client::ToLower(filter);
    std::vector<client::MenuRow> rows;
    for (const auto& entry : entries) {
        std::string label = "/" + entry.name + "  " + entry.summary;
        // Matched on the command and its summary, not the notes below: every
        // annotated command matched "turn".
        if (!client::MatchesFilter(needle, {label})) continue;
        if (entry.submits_prompt) label += "  (submits a prompt as your turn)";
        // Command::RunsBesideTurn: it answers at once instead of waiting for
        // the turn.
        if (entry.runs_beside_turn) label += "  (runs during a turn)";
        rows.push_back({std::move(label), entry.name, /*header=*/false});
    }
    return rows;
}

const plugins::ViewSpec& KeymapView::spec() const {
    // Not f1: on Mac keyboards F1 is a hardware brightness key by default
    // (needs Fn held, or "Use F1, F2, etc. keys as standard function keys"
    // enabled in System Settings) -- alt+h reaches every keyboard with no
    // configuration, and "h" for help is mnemonic.
    static const plugins::ViewSpec kSpec{kKeymapViewId, "key bindings",
                                         plugins::ViewPlacement::Modal, "alt+h"};
    return kSpec;
}

namespace {

// While a filter is typed, Escape is the menu's (it clears the filter, as
// its hint says), not the host's close.
std::function<bool()> WhileFiltering(std::shared_ptr<client::MenuMemory> memory) {
    return [memory = std::move(memory)] { return !memory->filter.empty(); };
}

}  // namespace

ftxui::Component KeymapView::component() {
    const auto memory = memory_;
    return ftxui::Make<client::RebuildingComponent>(stale_, [seams = seams_, theme = &theme_,
                                                             memory] {
        // Read once per open (UI thread): the filter runs over this copy.
        auto bindings = seams.ui->KeyBindings();
        const auto close = [ui = seams.ui] { ui->CloseView(kKeymapViewId); };
        return seams.widgets->FilterableMenuModal(
            [bindings = std::move(bindings)](const std::string& filter) {
                return BuildKeymapRows(bindings, filter);
            },
            {.window_title = "key bindings",
             .hint_line = " type a key, an action or what it does to filter  ·  esc: close",
             .empty_message = " (no bindings match)",
             .status = {.memory = memory}},
            // Nothing to pick: Enter closes it like Escape -- a reference,
            // not a picker.
            {.on_select = [close](const client::MenuRow&) { close(); }, .on_close = close},
            *theme);
    }, WhileFiltering(memory));
}

const plugins::ViewSpec& CommandsView::spec() const {
    static const plugins::ViewSpec kSpec{kCommandsViewId, "commands",
                                         plugins::ViewPlacement::Modal};
    return kSpec;
}

ftxui::Component CommandsView::component() {
    const auto memory = memory_;
    return ftxui::Make<client::RebuildingComponent>(stale_, [seams = seams_, theme = &theme_,
                                                             memory] {
        const auto close = [ui = seams.ui] { ui->CloseView(kCommandsViewId); };
        return seams.widgets->FilterableMenuModal(
            // The catalog read per build of the rows, not once per open: a
            // fetch that lands after the overlay opened (a fresh project,
            // a just-switched session) shows at the next keystroke instead
            // of "(no commands match)" until reopened.
            [ui = seams.ui](const std::string& filter) {
                return BuildCommandRows(ui->CommandCatalog(), filter);
            },
            {.window_title = "commands",
             .hint_line = " enter: insert into the prompt  ·  /help <command>: detail  ·  "
                          "esc: close",
             .empty_message = " (no commands match)",
             .status = {.memory = memory}},
            // The overlay is where you FIND a command: leaving it should not
            // mean retyping what you found.
            {.on_select =
                 [actions = seams.actions, close](const client::MenuRow& row) {
                     actions->InsertPrompt("/" + row.id + " ");
                     close();
                 },
             .on_close = close},
            *theme);
    }, WhileFiltering(memory));
}

bool KeymapCommand::Run(const std::vector<std::string>&, const std::string&) {
    ui_->ShowView(kKeymapViewId);  // arguments ignored: there is no per-binding detail
    return true;
}

bool HelpCommand::Run(const std::vector<std::string>& positional, const std::string&) {
    if (!positional.empty()) return false;  // /help <command>: the server's
    ui_->ShowView(kCommandsViewId);
    return true;
}

}  // namespace minimal::help_view
