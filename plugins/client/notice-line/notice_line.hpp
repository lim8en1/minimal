#pragma once

// The bundled notice line (render.hpp NoticeLine): the persistent notice, a
// failure kept until closed, with a clickable [x] on its first line; under it
// the temporary one. Each notice is one row per line, wrapped, in a capped
// scrolling viewport, colored by whether it is an error.

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/render.hpp"
#include "minimal/client/sdk/theme.hpp"

namespace minimal::client::notice_line {

class Line final : public plugins::NoticeLine {
public:
    ftxui::Element Render(const plugins::NoticeLineModel& model, const Theme& theme,
                          plugins::NoticeLineHits& hits) const override;
};

}  // namespace minimal::client::notice_line
