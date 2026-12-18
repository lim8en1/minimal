#pragma once

// checklist-view's one data path: the SDK's SessionFeed
// (sdk/session_feed.hpp -- the push stream, seeding, fallback polling and
// stale marks) over the checklist server plugin's endpoint
// (plugins/server/checklist/checklist_hub.hpp), plus the {todo} segment text
// derived from it. The segment and the panel only ever read its cache.

#include <string>
#include <vector>

#include "checklist_model.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/session_feed.hpp"

namespace minimal::checklist_view {

namespace plugins = minimal::client::plugins;

class ChecklistFeed {
public:
    using Feed = plugins::SessionFeed<Item>;
    using Timing = Feed::Timing;

    // Borrowed; either may be null (see SessionFeed).
    ChecklistFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, Timing timing);
    explicit ChecklistFeed(plugins::ClientApi* api, plugins::FocusProvider* focus = nullptr)
        : ChecklistFeed(api, focus, Timing{}) {}

    void SetHostUi(plugins::HostUi* ui) { feed_.SetHostUi(ui); }
    void SetFocus(const std::string& session_id) const { feed_.SetFocus(session_id); }

    // The {todo} segment's text for the session ("" when unknown or empty,
    // the unfilled-segment rule), stale-marked when the stream is down. Also
    // the focus hint.
    std::string SegmentText(const std::string& focused_session_id) const;

    struct SessionSnapshot {
        std::vector<Item> items;
        bool known = false;  // false: nothing fetched yet (render "fetching")
        bool stale = false;  // the stream is down; last-known items
    };
    SessionSnapshot Session(const std::string& session_id) const;

private:
    Feed feed_;
};

}  // namespace minimal::checklist_view
