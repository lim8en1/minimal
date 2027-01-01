#include "minimal/client/plugins/observer_events.hpp"

#include <algorithm>
#include <exception>
#include <iterator>
#include <set>

#include "minimal/common/logger.hpp"
#include "minimal/client/ui_policy.hpp"

namespace minimal::client::plugins {

namespace {

bool SameTab(const TabInfo& a, const TabInfo& b) {
    return a.tab_id == b.tab_id && a.session_id == b.session_id;
}

}  // namespace

int UnitSessions(const AppState::TabSnapshot& tab) {
    int sessions = 0;
    for (std::size_t i = 0; i < tab.members.size(); ++i) {
        // A session unit's root counts whatever started it (a run opened in
        // a tab of its own is that tab's unit).
        const bool root = i == 0 && tab.unit_kind == UnitKind::kSession;
        if (root || !tab.members[i].run) ++sessions;
    }
    return sessions;
}

std::vector<ObserverEvent> ObserverEventDeriver::Derive(
    const std::vector<AppState::TabSnapshot>& tabs) {
    using Kind = ObserverEvent::Kind;
    std::vector<ObserverEvent> events;
    std::set<std::string> present;
    TabInfo focused;
    ++pass_;

    for (const auto& snap : tabs) {
        TabInfo info;
        info.tab_id = snap.tab_id;
        info.session_id = snap.session_id;
        info.display_name = snap.display_name;
        info.model = snap.model;
        info.agent_preset = snap.agent_preset;
        info.view_id = snap.view_id;
        present.insert(snap.tab_id);
        if (snap.is_focused) focused = info;

        auto [it, opened] = seen_.try_emplace(snap.tab_id);
        Seen& seen = it->second;
        // The tab shows another member of its unit now: its turn counters
        // are that session's, and a swap is no turn of either (the focus
        // change below says the shown session moved).
        const bool swapped =
            !opened && seen.info.session_id != info.session_id && !seen.info.session_id.empty();
        if (swapped) {
            seen.turns_started = snap.turns_started;
            seen.turns_ended = snap.turns_ended;
        }
        seen.info = info;
        if (opened) events.push_back({Kind::TabOpened, info});

        // A turn is the VIEW's (one session shown, whichever tabs show it):
        // replayed against the view's counters, so a session in two tabs
        // reports each edge once, and a tab that opens on a view already
        // seen (a popped-out member) starts where it stands. A view never
        // seen starts where the tab does: at zero for a new tab, its turns
        // all new; where the tab stood for one swapped onto it.
        ViewTurns tab_turns{seen.turns_started, seen.turns_ended, info.session_id};
        ViewTurns& replay = info.view_id.empty()
                                ? tab_turns
                                : views_.try_emplace(info.view_id, tab_turns).first->second;
        if (replay.session_id != info.session_id) replay = tab_turns;

        // Turns are strictly sequential (a session never starts one before
        // the last ended), so the edges replay in order. Only the LAST turn's
        // outcome is known; two turns inside one frame both report it.
        for (;;) {
            if (replay.started == replay.ended && replay.started < snap.turns_started) {
                events.push_back({Kind::TurnStarted, info});
                ++replay.started;
            } else if (replay.ended < replay.started && replay.ended < snap.turns_ended) {
                events.push_back({Kind::TurnCompleted, info, snap.last_turn_completed});
                ++replay.ended;
            } else {
                break;
            }
        }
        replay = {snap.turns_started, snap.turns_ended, info.session_id, pass_};
        seen.turns_started = snap.turns_started;
        seen.turns_ended = snap.turns_ended;

        if (!snap.session_id.empty()) {
            const SessionMetadata metadata{snap.display_name, snap.model, snap.agent_preset,
                                           snap.permission_mode};
            if (metadata != seen.metadata) {
                seen.metadata = metadata;
                events.push_back({Kind::SessionMetadata, info, true, metadata});
            }
        }

        // The unit's size: a change, or a tab opening on a unit of several
        // (a stored unit, a group) -- one session (or none yet) is where
        // every tab starts, never news.
        const int sessions = UnitSessions(snap);
        if (sessions != seen.sessions && std::max(sessions, seen.sessions) > 1) {
            ObserverEvent event;
            event.kind = Kind::UnitMembers;
            event.tab = info;
            event.sessions = sessions;
            events.push_back(std::move(event));
        }
        seen.sessions = sessions;
    }

    // A view no tab shows any more is kept (its slot may be shown again, its
    // turns where they stood), the least recently shown forgotten past the
    // bound.
    for (;;) {
        std::size_t unshown = 0;
        auto oldest = views_.end();
        for (auto it = views_.begin(); it != views_.end(); ++it) {
            if (it->second.last_shown == pass_) continue;
            ++unshown;
            if (oldest == views_.end() || it->second.last_shown < oldest->second.last_shown) {
                oldest = it;
            }
        }
        if (unshown <= kObserverUnshownViews) break;
        views_.erase(oldest);
    }

    for (auto it = seen_.begin(); it != seen_.end();) {
        if (present.count(it->first) != 0) {
            ++it;
            continue;
        }
        events.push_back({Kind::TabClosed, it->second.info});
        it = seen_.erase(it);
    }

    if (!SameTab(focused, focused_)) {
        focused_ = focused;
        events.push_back({Kind::FocusChanged, focused});
    }
    return events;
}

void ObserverDispatcher::Deliver(const std::vector<ObserverEvent>& events) {
    using Kind = ObserverEvent::Kind;
    const auto& observers = registry_.All();
    for (std::size_t i = 0; i < observers.size(); ++i) {
        const auto& observer = observers[i];
        // Whose it is, for the warnings: the plugin to disable or report.
        const std::string& owner = registry_.owners()[i];
        const std::string_view who = owner.empty() ? std::string_view("<core>") : owner;
        int& throws = throws_[observer.get()];
        for (const auto& event : events) {
            if (throws >= kMaxPluginThrows) break;
            try {
                switch (event.kind) {
                    case Kind::TabOpened:       observer->OnTabOpened(event.tab); break;
                    case Kind::TabClosed:       observer->OnTabClosed(event.tab); break;
                    case Kind::FocusChanged:    observer->OnFocusChanged(event.tab); break;
                    case Kind::TurnStarted:     observer->OnTurnStarted(event.tab); break;
                    case Kind::TurnCompleted:
                        observer->OnTurnCompleted(event.tab, event.completed);
                        break;
                    case Kind::SessionMetadata:
                        observer->OnSessionMetadata(event.tab, event.metadata);
                        break;
                    case Kind::UnitMembers:
                        observer->OnUnitMembers(event.tab, event.sessions);
                        break;
                }
                throws = 0;   // CONSECUTIVE throws disable (kMaxPluginThrows), like every guard
            } catch (const std::exception& error) {
                ++throws;
                common::DefaultLogger().warn("client plugin '{}': observer threw: {}{}", who,
                                             error.what(),
                                             throws >= kMaxPluginThrows ? " -- disabled" : "");
            } catch (...) {
                ++throws;
                common::DefaultLogger().warn(
                    "client plugin '{}': observer threw a non-standard exception{}", who,
                    throws >= kMaxPluginThrows ? " -- disabled" : "");
            }
        }
    }
}

void ObserverPump::Run() {
    if (registry_.All().empty()) return;
    const std::uint64_t version = app_.UiVersion();
    if (ran_ && version == last_version_) return;
    ran_ = true;
    last_version_ = version;
    const auto events = deriver_.Derive(app_.GetAllTabs(/*include_tool_output=*/false));
    if (!events.empty()) dispatcher_.Deliver(events);
}

}  // namespace minimal::client::plugins
