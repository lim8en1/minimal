#pragma once

// A key action a plugin declares: the prompt editor's and the chat surface's
// (their slots' Actions()), and a view's own (ViewSpec::actions).

#include <string>
#include <vector>

namespace minimal::client::plugins {

// Registered into the keymap at startup -- `default_key` only where
// keybindings.json binds nothing -- and listed in the keymap help with
// `description`. Ids are prefixed by convention ("prompt.", "chat.", a
// view's id, "list." for the list widget's own).
struct DeclaredAction {
    std::string id;
    std::string default_key;
    std::string description;
    // Keys the implementation also answers this action on, whatever
    // keybindings.json says (the prompt editor's word aliases: alt+left,
    // ctrl+left, ...). Global actions see a key first, so startup warns
    // when one of them is bound to such a key -- a keybindings.json from an
    // older version can still hold one.
    std::vector<std::string> fixed_keys = {};
};

}  // namespace minimal::client::plugins
