#include "minimal/client/keybindings.hpp"

#include <filesystem>
#include <system_error>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/common/read_file.hpp"

namespace minimal::client {

namespace {

// The shipped defaults (bundled/keybindings.json seeds the same content). Every
// name here is a core action; the file may add any others.
const std::unordered_map<std::string, std::string>& DefaultBindings() {
    static const std::unordered_map<std::string, std::string> kDefaults{
        {"tab.next", "alt+down"},
        {"tab.previous", "alt+up"},
        // Straight to the Nth tab -- the number the tab bar prints before
        // each name. alt+digit is ESC+digit, a distinct encoding from the
        // plain digit the editor types.
        {"tab.goto.1", "alt+1"},
        {"tab.goto.2", "alt+2"},
        {"tab.goto.3", "alt+3"},
        {"tab.goto.4", "alt+4"},
        {"tab.goto.5", "alt+5"},
        {"tab.goto.6", "alt+6"},
        {"tab.goto.7", "alt+7"},
        {"tab.goto.8", "alt+8"},
        {"tab.goto.9", "alt+9"},
        // Moves within the focused tab's unit (keybinding_dispatch.cpp,
        // MemberMoveTarget). Never alt+left/right or alt+b/f: global actions
        // dispatch BEFORE the prompt editor, and those are its word motion
        // (macOS Option+arrow sends ESC b / ESC f). alt+, and alt+. read as
        // < and > (the sibling steps); alt+- and alt+= a level up and down;
        // alt+0 the top. Not alt+[ / alt+]: after ESC those open a CSI / OSC
        // sequence the terminal parser waits to complete.
        {"member.previous", "alt+,"},
        {"member.next", "alt+."},
        {"member.launcher", "alt+-"},
        {"member.first_child", "alt+="},
        {"member.root", "alt+0"},
        // The shown run, into a tab of its own ("window").
        {"member.pop_out", "alt+w"},
        // The rescue jumps, across every unit: the next run waiting on you,
        // the next failed one.
        {"jump.attention", "alt+a"},
        {"jump.failed", "alt+e"},
        // The follow rule (a blocking run shown when it starts, over an
        // empty prompt on its launcher): on by default.
        {"tree.follow", "alt+n"},
        {"session.picker", "ctrl+o"},
        {"agent.picker", "alt+g"},
        {"model.picker", "alt+m"},
        {"permission.cycle", "shift+tab"},
        {"session.pause", "alt+p"},
        // Panel focus cycling among VISIBLE plugin panels: the focused one
        // alone receives key events (keybinding_dispatch.cpp). Not bare
        // ctrl-letters: global actions dispatch BEFORE the prompt editor, and
        // ctrl+e (the old prev default) is the editor's end-of-line -- it
        // was dead in the prompt. ctrl+alt+letter pairs with the other
        // ctrl+alt chords below and shadows no editing key.
        {"panel.focus.next", "ctrl+alt+n"},
        {"panel.focus.prev", "ctrl+alt+p"},
        {"tab.close", "ctrl+w"},
        {"chat.load_older", "pageup"},
        // Closes the persistent (error) notice -- the keyboard twin of its
        // [x]. alt+x: unclaimed by the editor and every other core action.
        {"notice.dismiss", "alt+x"},
        {"turn.cancel", "escape"},
        // Move the running tool calls to the background (bash, python_exec):
        // the turn continues, their results arrive later. Not alt+b: that is
        // the editor's word-left (macOS Option+left sends ESC b). ctrl+alt+b
        // pairs with the other ctrl+alt chords and shadows no editing key.
        {"turn.background", "ctrl+alt+b"},
        {"app.quit", "ctrl+q"},
    };
    return kDefaults;
}

// Keys handled directly by keybinding_dispatch.cpp's HandleGlobalKey (e.g.
// the hardcoded Event::CtrlC busy-cancel/idle-quit branch), never routed
// through ResolvedKeymap::Matches -- so a user/default binding to one of
// these is accepted with no parse error and simply never fires. Checked in
// ApplyDefaults() the same way a normal collision is, but never inserted
// into bindings_ since these aren't real, rebindable actions.
const std::unordered_map<std::string, std::string>& ReservedKeys() {
    static const std::unordered_map<std::string, std::string> kReserved{
        {"app cancel/quit (Event::CtrlC, keybinding_dispatch.cpp)", "ctrl+c"},
    };
    return kReserved;
}

// Core actions that are gone, and what took their place ("" nothing). A file
// naming one is kept as it is (unknown names are kept, see the header) but
// said at startup: the binding is inert. `minimal-server --migrate-config`
// rewrites it (startup/config_migration.cpp keeps the same table).
const std::unordered_map<std::string, std::string>& RemovedActions() {
    static const std::unordered_map<std::string, std::string> kRemoved{
        {"group.next", "member.next"},
        {"group.previous", "member.previous"},
        {"tab.filter_group", ""},
        {"tab.filter_agents", ""},
    };
    return kRemoved;
}

}  // namespace

Keybindings Keybindings::Parse(std::string_view json) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(json);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("keybindings.json is not valid JSON: ") + e.what());
    }
    if (!doc.is_object()) {
        throw std::runtime_error("keybindings.json must be a JSON object of action -> key");
    }

    Keybindings out;
    std::vector<std::pair<std::string, std::string>> seen;   // (key, action): collision detection
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        // A comment, as in every JSON config file: kept as an action it was
        // warned about at startup, and one with a non-string value threw the
        // user's whole file away.
        if (it.key().rfind("//", 0) == 0) continue;
        if (!it.value().is_string()) {
            throw std::runtime_error("keybindings.json: value for '" + it.key() +
                                     "' must be a string");
        }
        const std::string key = it.value().get<std::string>();
        // Two actions on one key are silently ordered by source iteration today
        // -- warn, so a rebinding that shadows another is visible at startup.
        // KeysCollide compares the physical key, not the raw string: "ctrl+j"
        // and "enter" (or "ctrl+alt+j" and "alt+enter") are the same press to
        // FTXUI even though their specs differ, and a user who binds one while
        // another action owns the other gets a binding that never fires.
        // An empty key is unbound on purpose: two unbound actions share no key.
        // A removed action fires nothing, so it fights no key (it is named
        // below).
        const bool removed_action = IsRemovedAction(it.key());
        for (const auto& [other_key, other_action] : seen) {
            if (removed_action) break;
            if (!KeysCollide(key, other_key)) continue;
            // NOT "the first wins": bindings_ keeps every action's own key
            // independently (below), so both actions stay configured to this
            // key. Which one actually fires is decided by
            // keybinding_dispatch.cpp's HandleGlobalKey -- a fixed if-chain
            // checked in source order, unrelated to JSON iteration order.
            out.warnings_.push_back(
                "keybindings.json: '" + key + "' for '" + it.key() + "' and '" + other_key +
                "' for '" + other_action +
                "' are the same key -- only one can fire at runtime, decided by "
                "keybinding_dispatch.cpp's dispatch order, not by this file");
            break;
        }
        if (!key.empty() && !removed_action) seen.emplace_back(key, it.key());
        // Unknown action names are KEPT: a client plugin (E5) registers views
        // addressable from here by runtime-chosen ids, and this file may predate
        // or postdate any given build. See the header comment.
        out.bindings_[it.key()] = key;
        if (const auto removed = RemovedActions().find(it.key()); removed != RemovedActions().end()) {
            out.warnings_.push_back(
                "keybindings.json: '" + it.key() + "' is no longer an action" +
                (removed->second.empty() ? std::string(" (a tab is a unit now; nothing replaces it)")
                                         : " ('" + removed->second + "' replaced it)") +
                " -- its key does nothing; `minimal-server --migrate-config` rewrites the file");
        }
    }
    return out;
}

Keybindings Keybindings::Load(const std::filesystem::path& config_dir) {
    const auto path = config_dir / "keybindings.json";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        // A fresh config dir is the normal first-run state: the defaults stand.
        Keybindings out;
        out.bindings_ = DefaultBindings();
        if (ec) {
            // NOT the same as "no file": a stat error (permission denied on
            // the config dir, a dangling symlink loop) silently falling into
            // the fresh-dir path hid the real problem behind a working-
            // looking default setup.
            out.warnings_.push_back("could not stat keybindings.json (" + ec.message() +
                                    "); using default keybindings");
        }
        return out;
    }
    // The shared bounded reader: an ifstream blocked on a FIFO, read an
    // oversized file whole, and ended an I/O error like end of file (a
    // directory read as an empty, malformed file).
    auto read = common::ReadFile(path);
    if (!read.ok()) throw std::runtime_error(path.string() + " cannot be read: " + read.error);
    const std::string contents = std::move(read.contents);
    // Parse names only "keybindings.json"; say which one.
    Keybindings parsed = [&] {
        try {
            return Parse(contents);
        } catch (const std::exception& e) {
            throw std::runtime_error(path.string() + ": " + e.what());
        }
    }();
    // Defaults fill actions the user's file does not mention, so an upgrade that
    // adds a core action still works without rewriting anyone's file. The user's
    // own binding always wins over the default for the same action.
    parsed.ApplyDefaults();
    return parsed;
}

bool Keybindings::IsCoreAction(std::string_view action) {
    return DefaultBindings().count(std::string(action)) != 0;
}

bool Keybindings::IsRemovedAction(std::string_view action) {
    return RemovedActions().count(std::string(action)) != 0;
}

void Keybindings::ApplyDefaults() {
    // emplace, not assignment: the user's own binding always wins over the
    // default for the same action.
    for (const auto& [action, key] : DefaultBindings()) {
        // Bound already (the user's own key, or an earlier call): the default
        // is not applied, so it collides with nothing.
        if (bindings_.count(action) != 0) continue;
        // CROSS-SOURCE collision warning: Parse only sees the user's file, so
        // a user key that fights a DEFAULT over the same physical key was
        // invisible -- the dispatch order (user table built first, defaults
        // emplaced into it) decides silently, exactly like the in-file case
        // above. Warning-only: the winning binding is unchanged.
        for (const auto& [existing_action, existing_key] : bindings_) {
            // A removed action fires nothing: it fights no default (loading
            // named it already).
            if (IsRemovedAction(existing_action)) continue;
            if (existing_action != action && KeysCollide(existing_key, key)) {
                // NOT "the user binding wins": both actions stay independently
                // bound to this key in bindings_ (emplace below never
                // overwrites `existing_action`'s entry). Which one actually
                // fires is decided by keybinding_dispatch.cpp's fixed dispatch
                // order, not by which table this loop happened to insert from.
                warnings_.push_back(
                    "keybindings.json: default '" + key + "' for '" + action +
                    "' collides with the binding for '" + existing_action +
                    "' on the same key -- only one can fire at runtime, decided by "
                    "keybinding_dispatch.cpp's dispatch order, not by this file");
            }
        }
        bindings_.emplace(action, key);
    }
    // Keys HandleGlobalKey consumes directly (keybinding_dispatch.cpp),
    // bypassing the ResolvedKeymap dispatch entirely -- not real actions, so
    // they're never inserted into bindings_, but a user/default binding on
    // one of these keys is silently unreachable. Warn the same way an
    // ordinary collision does.
    for (const auto& [reserved_name, reserved_key] : ReservedKeys()) {
        for (const auto& [existing_action, existing_key] : bindings_) {
            if (IsRemovedAction(existing_action)) continue;   // fires nothing
            if (KeysCollide(existing_key, reserved_key)) {
                warnings_.push_back("keybindings.json: '" + existing_key + "' bound to '" +
                                    existing_action + "' can never fire -- " +
                                    reserved_key + " is reserved for " + reserved_name +
                                    ", consumed before any action dispatch");
            }
        }
    }
}

std::string Keybindings::KeyFor(std::string_view action, std::string_view fallback) const {
    if (const auto it = bindings_.find(std::string(action)); it != bindings_.end()) {
        return it->second;
    }
    return std::string(fallback);
}

bool Keybindings::EnsureDefault(std::string_view action, std::string_view key,
                                std::string* collides_with) {
    if (collides_with != nullptr) collides_with->clear();   // a reused out-param: no stale name
    if (key.empty()) return false;
    const std::string name(action);
    if (bindings_.find(name) != bindings_.end()) return false;
    if (collides_with != nullptr) {
        const std::string spec(key);
        // A reserved key first: consumed before any action, so the default
        // can never fire (ApplyDefaults says the same for the user's file).
        for (const auto& [reserved_name, reserved_key] : ReservedKeys()) {
            if (KeysCollide(spec, reserved_key)) *collides_with = reserved_name;
        }
        for (const auto& [existing_action, existing_key] : bindings_) {
            if (!collides_with->empty()) break;
            if (IsRemovedAction(existing_action)) continue;   // fires nothing
            if (KeysCollide(existing_key, spec)) *collides_with = existing_action;
        }
    }
    bindings_.emplace(name, std::string(key));
    return true;
}

}  // namespace minimal::client
