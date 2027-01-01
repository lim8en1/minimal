#pragma once

// The frame a delivered signal arrives in: `<signal source="s" signal="n"
// key="v"...>`, then `</signal>` for an empty body, else "\n" + body +
// "\n</signal>". The server's signal router writes it into the session's
// User row; the client takes it apart again to draw the row as a signal, not
// as something the person typed. One file for both, so the reader cannot
// drift from the writer.

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minimal::common {

// How the frame opens: it always names its source first.
inline constexpr std::string_view kSignalFrameOpening = "<signal source=\"";

// The one name rule for channel names, signal names and attribute keys --
// both halves of a "channel/signal" selector: lowercase alphanumerics plus
// '.', '_' and '-'. One charset everywhere means a selector is unambiguously
// split on the FIRST '/', and no case-confusion can smuggle a near-miss name
// past a restricted allowlist. Producers validate their own config against it.
constexpr bool IsValidSignalName(std::string_view name) {
    if (name.empty()) return false;
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// The <signal> wrapper around delivered content -- the provenance frame that
// tells the model where a message came from and that its text is UNTRUSTED
// (external signal content is attacker-adjacent in every mode: the allowlist
// gates shape, never content). Attribute keys outside IsValidSignalName or
// naming the frame's own source/signal are silently dropped and values are
// escaped (backslash, quote; control chars dropped), so one entry cannot
// break out of its attribute; values are otherwise verbatim. `from` passes:
// it is provenance the router's session path supplies itself, so a caller
// wrapping an UNTRUSTED map strips it first (the router does so for external
// meta). The body is escaped too ('&' -> "&amp;", '<' -> "&lt;"), so content
// cannot close the tag early and forge a nested <signal> frame, nor pass for
// an escaped one. `source` must not be empty (nor only control characters):
// a frame without one is not a frame to ParseSignalFrame; the callers take it
// from IsValidSignalName-checked names.
std::string WrapSignal(const std::string& source, const std::string& signal,
                       const std::map<std::string, std::string>& attributes,
                       const std::string& content);

// A frame taken apart: WrapSignal's inputs back, the body unescaped.
struct SignalFrame {
    std::string source{};
    std::string signal{};   // "" for a session message
    // In frame order (WrapSignal writes them sorted by key).
    std::vector<std::pair<std::string, std::string>> attributes{};
    std::string body{};
};

// nullopt for anything that is not exactly WrapSignal's shape -- a reader
// then keeps the text as it was stored rather than guess.
std::optional<SignalFrame> ParseSignalFrame(std::string_view text);

// Whether `text` is a delivered signal: exactly what the chat draws as one,
// so every reader that passes over signals passes over the same rows.
inline bool IsSignalFrame(std::string_view text) {
    return ParseSignalFrame(text).has_value();
}

}  // namespace minimal::common
