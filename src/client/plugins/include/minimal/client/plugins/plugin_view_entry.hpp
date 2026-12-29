#pragma once

// Host-side (not SDK): a registered view's runtime dispatch entry.

#include <string>

#include <ftxui/component/component.hpp>
#include <ftxui/screen/box.hpp>

#include "minimal/client/sdk/views.hpp"

namespace minimal::client::plugins {

// A registered view's runtime dispatch entry: the view's own spec, its
// (already-constructed) component, and whether it is currently visible
// (panels toggle; modals stage into the host's modal layer on open). `view`
// is a non-owning pointer into a ViewRegistry's heap-owned Views -- safe
// regardless of the registry's own address, since a registry only ever
// relocates its OWN vector of unique_ptrs, never the pointees. Lives here
// (not in the client's bootstrap/dispatch code) so both the startup sequence
// that builds the list and the global-keybinding dispatch that reads it can
// share one definition without one including the other.
struct PluginViewEntry {
    const View* view{};
    ftxui::Component component{};
    bool visible = false;
    // The panel-focus rule (keybinding_dispatch.hpp), which side views share:
    // at most ONE visible panel or side view is focused; it holds the keyboard (offered every key first; what
    // it declines never reaches the prompt, but a printable key it declines
    // returns the keyboard to the prompt and is typed there), and the frame renders its
    // chrome (border + title). Opening a panel by its key takes focus;
    // closing the focused one gives the keyboard back to the prompt. Modals
    // never use it (they stage into the modal layer whole).
    bool focused = false;
    // What keybindings and view hints address: the client-plugins.json alias
    // that renamed the view, else spec().id.
    std::string surface_id{};
    // The registering plugin ("" for core): with spec().id, what that plugin's
    // own view requests address (ViewRequest::plugin).
    std::string plugin{};
    // Whether the last laid-out frame drew it (FrameRenderer), and where,
    // border included: a visible view may not be drawn -- a panel with no
    // room, a side view's overlay while the keyboard is elsewhere -- and one
    // not drawn takes no mouse event, since the box it hit-tests against is
    // stale.
    bool drawn = false;
    ftxui::Box box = {};
};

// Whether the frame lays the view out itself -- a panel or a side view, as
// opposed to a modal in the modal layer: these take focus, and the frame
// draws their chrome.
inline bool IsDocked(ViewPlacement placement) { return placement != ViewPlacement::Modal; }

}  // namespace minimal::client::plugins
