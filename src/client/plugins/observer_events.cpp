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
        if (!opened && seen.info.session_id != info.session_id && !seen.info.session_id.empty()) {
            seen.turns_started = snap.turns_started;
            seen.turns_ended = snap.turns_ended;
        }
        // A tab that opens on a view another tab shows already (a popped-out
        // member) starts where that one stands: its turns were reported
        // there. A view never seen starts at zero, its turns all new.
        if (opened) {
            if (const auto view = views_.find(info.view_id);
                !info.view_id.empty() && view != views_.end()) {
                seen.turns_started = view->second.started;
                seen.turns_ended = view->second.ended;
            }
        }
        seen.info = info;
        if (opened) events.push_back({Kind::TabOpened, info});

        // Turns are strictly sequential (a session never starts one before
        // the last ended), so the edges replay in order. Only the LAST turn's
        // outcome is known; two turns inside one frame both report it.
        for (;;) {
            if (seen.turns_started == seen.turns_ended && seen.turns_started < snap.turns_started) {
                events.push_back({Kind::TurnStarted, info});
                ++seen.turns_started;
            } else if (seen.turns_ended < seen.turns_started &&
                       seen.turns_ended < snap.turns_ended) {
                events.push_back({Kind::TurnCompleted, info, snap.last_turn_completed});
                ++seen.turns_ended;
            } else {
                break;
            }
        }
        seen.turns_started = snap.turns_started;
        seen.turns_ended = snap.turns_ended;
        if (!snap.view_id.empty()) views_[snap.view_id] = {snap.turns_started, snap.turns_ended};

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

    // A view no tab shows any more is forgotten: shown again, it is a slot
    // made anew.
    for (auto it = views_.begin(); it != views_.end();) {
        const bool shown = std::any_of(tabs.begin(), tabs.end(), [&](const auto& snap) {
            return snap.view_id == it->first;
        });
        it = shown ? std::next(it) : views_.erase(it);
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
    for (const auto& observer : registry_.All()) {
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
                common::DefaultLogger().warn("plugin observer threw: {}{}", error.what(),
                                             throws >= kMaxPluginThrows ? " -- disabled" : "");
            } catch (...) {
                ++throws;
                common::DefaultLogger().warn("plugin observer threw a non-standard exception{}",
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
