#pragma once

// tasks-view's one data path: the SDK's SessionFeed (sdk/session_feed.hpp)
// over the tasks server plugin's endpoint (plugins/server/tasks), plus what
// this view derives from it -- the segment text and live elapsed time.
//
// ELAPSED TIME: the server pushes on state changes only, so a running task's
// elapsed_ms is as of its push. Session() advances running tasks by the time
// since the entry arrived -- this client's steady clock, never the server's,
// which may be skewed.

#include <string>
#include <vector>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/session_feed.hpp"
#include "tasks_model.hpp"

namespace minimal::tasks_view {

namespace plugins = minimal::client::plugins;

class TasksFeed {
public:
    using Feed = plugins::SessionFeed<Task>;
    using Clock = Feed::Clock;
    using Timing = Feed::Timing;

    // Borrowed; either may be null (see SessionFeed).
    TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus, Timing timing);
    explicit TasksFeed(plugins::ClientApi* api, plugins::FocusProvider* focus = nullptr)
        : TasksFeed(api, focus, Timing{}) {}

    void SetHostUi(plugins::HostUi* ui) { feed_.SetHostUi(ui); }
    void SetFocus(const std::string& session_id) const { feed_.SetFocus(session_id); }

    // The {tasks} segment's text for the session ("" when nothing runs or
    // nothing is known), stale-marked when the stream is down. Also the focus
    // hint.
    std::string SegmentText(const std::string& focused_session_id) const;

    struct SessionSnapshot {
        std::vector<Task> tasks;  // running ones' elapsed_ms advanced to now
        bool known = false;       // false: nothing fetched yet
        bool stale = false;       // the stream is down; last-known tasks
    };
    SessionSnapshot Session(const std::string& session_id) const;

private:
    Clock now_;
    Feed feed_;
};

}  // namespace minimal::tasks_view
