#pragma once

// User keybindings: action name -> key, read from <config>/keybindings.json
// (ARCHITECTURE.md "Customization surface"). Remapping is user config, not a
// nicety: terminals disagree on what they can even encode -- Shift+Enter is
// indistinguishable from Enter without the kitty keyboard protocol / CSI-u --
// so the default newline-in-prompt is the portable Alt+Enter and a user whose
// terminal CAN send Shift+Enter remaps it in this file.
//
// TOLERANCE IS LOAD-BEARING: the file must accept action names nothing in this
// build knows. Client plugins (E5) register views addressable from here by
// their runtime-chosen ids, and a theme shared with a newer build must keep
// loading -- so unknown names are KEPT, not rejected, exactly the theme's
// unknown-role rule. A value that is not a string is a malformed file and
// fails the load, naming the action. A key starting with "//" is a comment,
// whatever its value, as in every JSON config file.

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace minimal::client {

class Keybindings {
public:
    // Parses a keybindings document. Throws std::runtime_error naming the
    // offending action on malformed content.
    static Keybindings Parse(std::string_view json);

    // Loads <config_dir>/keybindings.json. Missing file -> the defaults below
    // (a fresh config dir is a normal state, not an error); malformed file ->
    // throws, naming the path.
    static Keybindings Load(const std::filesystem::path& config_dir);

    // Fills every core action the table does not already name with its default
    // -- the same fill Load applies after a successful parse. The
    // malformed-file fallback (which starts from a Parse("{}") table) calls it
    // too: a broken file must degrade to the defaults, not to "nothing bound".
    void ApplyDefaults();

    // The key for an action, or `fallback` when neither the user's file nor the
    // defaults define one. Every core action HAS a default, so the fallback is
    // for plugin-registered actions a user's older file predates.
    std::string KeyFor(std::string_view action, std::string_view fallback = "") const;

    // Registers `key` as the default for `action` ONLY when nothing already
    // binds it -- the runtime-default half of the plugin view flow (E5): a
    // plugin registers its view id with a suggested key, and the user's file
    // (or an earlier plugin) always wins. Returns whether it took effect.
    // `collides_with` (optional; cleared first): set to an action already
    // bound to the same physical key (KeysCollide), or to the reserved key's
    // owner (ctrl+c), when the default took effect beside one -- only one of
    // the two can fire, so the caller says so.
    bool EnsureDefault(std::string_view action, std::string_view key,
                       std::string* collides_with = nullptr);

    // The file's own names, including ones nothing in this build binds. What an
    // E5 plugin registry consults before registering its runtime defaults.
    const std::unordered_map<std::string, std::string>& all() const { return bindings_; }

    // Whether `action` is one of core's own (every one has a default).
    static bool IsCoreAction(std::string_view action);
    // Whether `action` was one of core's and is gone (group.next, the tab
    // filters): loading warns about it by name, with what replaced it.
    static bool IsRemovedAction(std::string_view action);

    // What loading noticed but did not refuse (two actions on one key, a
    // binding on a reserved key, an unreadable config dir): the caller says
    // them where the rest of startup's warnings go -- stderr, before the
    // TUI takes the screen -- not into a log file nobody is reading.
    const std::vector<std::string>& warnings() const { return warnings_; }

private:
    std::unordered_map<std::string, std::string> bindings_;
    std::vector<std::string> warnings_;
};

}  // namespace minimal::client
