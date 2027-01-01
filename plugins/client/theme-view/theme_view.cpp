#include "theme_view.hpp"

#include <memory>
#include <utility>

#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/rebuilding.hpp"

namespace minimal::theme_view {

std::vector<client::MenuRow> BuildThemeRows(const std::vector<std::string>& names,
                                            const std::string& current,
                                            const std::string& filter) {
    const std::string needle = client::ToLower(filter);
    std::vector<client::MenuRow> rows;
    for (const auto& name : names) {
        if (!client::MatchesFilter(needle, {name})) continue;
        // The id stays the bare name: SetTheme takes it verbatim.
        rows.push_back({(name == current ? "● " : "  ") + name, name, /*header=*/false});
    }
    return rows;
}

const plugins::ViewSpec& ThemeView::spec() const {
    static const plugins::ViewSpec kSpec{kViewId, "switch theme", plugins::ViewPlacement::Modal};
    return kSpec;
}

ftxui::Component ThemeView::component() {
    // While a filter is typed, Escape clears it (the menu's hint says so)
    // instead of the host closing the picker.
    const auto memory = memory_;
    return ftxui::Make<client::RebuildingComponent>(stale_, [seams = seams_, theme = &theme_,
                                                             memory] {
        auto names = seams.ui->ThemeNames();
        // No themes at all is not a filter matching none.
        const char* empty = names.empty() ? " (no themes found)" : " (no themes match)";
        const auto close = [ui = seams.ui] { ui->CloseView(kViewId); };
        return seams.widgets->FilterableMenuModal(
            [names = std::move(names), current = theme->name()](const std::string& filter) {
                return BuildThemeRows(names, current, filter);
            },
            {.window_title = "switch theme",
             .hint_line = " enter: switch  ·  esc: close",
             .empty_message = empty,
             .status = {.memory = memory}},
            {.on_select =
                 [actions = seams.actions, close](const client::MenuRow& row) {
                     close();
                     actions->SetTheme(row.id);
                 },
             .on_close = close},
            *theme);
    }, [memory] { return !memory->filter.empty(); });
}

bool ThemeCommand::Run(const std::vector<std::string>& positional, const std::string&) {
    if (positional.empty()) {
        seams_.ui->ShowView(kViewId);
    } else {
        seams_.actions->SetTheme(positional.front());
    }
    return true;
}

}  // namespace minimal::theme_view
