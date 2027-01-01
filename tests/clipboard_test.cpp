// chat-view's clipboard route: which command an environment gets, running
// one with the text on its stdin (bounded), and the OSC 52 fallback's bytes.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "clipboard.hpp"
#include "minimal/client/sdk/host.hpp"
#include "minimal/testing/temp_dir.hpp"

using minimal::client::chat_view::ClipboardCommands;
using minimal::client::chat_view::ClipboardResult;
using minimal::client::chat_view::CopyToClipboard;
using minimal::client::chat_view::Osc52Sequence;
using minimal::client::chat_view::RunClipboardCommand;

namespace {

auto EnvOf(std::map<std::string, std::string> vars) {
    return [vars = std::move(vars)](const char* name) -> const char* {
        const auto it = vars.find(name);
        return it == vars.end() ? nullptr : it->second.c_str();
    };
}

// Records what would have gone to the terminal.
class TerminalUi final : public minimal::client::plugins::HostUi {
public:
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<minimal::client::plugins::KeyBindingInfo> KeyBindings() const override {
        return {};
    }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override {
        return {};
    }
    std::vector<std::string> ThemeNames() const override { return {}; }
    bool WriteToTerminal(std::string_view bytes) override {
        written.emplace_back(bytes);
        return true;
    }
    std::vector<std::string> written;
};

// Pretends to be an SSH session, so CopyToClipboard tries no clipboard
// command (the test must never fill the real clipboard) and goes to OSC 52.
class OverSsh {
public:
    OverSsh() {
        if (const char* previous = std::getenv("SSH_TTY")) previous_ = previous;
        ::setenv("SSH_TTY", "/dev/pts/test", 1);
    }
    ~OverSsh() {
        if (previous_) {
            ::setenv("SSH_TTY", previous_->c_str(), 1);
        } else {
            ::unsetenv("SSH_TTY");
        }
    }
    OverSsh(const OverSsh&) = delete;
    OverSsh& operator=(const OverSsh&) = delete;

private:
    std::optional<std::string> previous_;
};

}  // namespace

TEST_CASE("clipboard: OSC 52 carries the text base64'd", "[clipboard]") {
    CHECK(Osc52Sequence("") == "\x1b]52;c;\x1b\\");
    CHECK(Osc52Sequence("f") == "\x1b]52;c;Zg==\x1b\\");
    CHECK(Osc52Sequence("fo") == "\x1b]52;c;Zm8=\x1b\\");
    CHECK(Osc52Sequence("foo") == "\x1b]52;c;Zm9v\x1b\\");
    CHECK(Osc52Sequence("line 1\nl\xc3\xa9") == "\x1b]52;c;bGluZSAxCmzDqQ==\x1b\\");
}

// The terminal's limit (kOsc52MaxBytes, 100 KiB) is on the sequence it reads:
// 90 KiB of text is a ~120 KiB sequence the terminal would drop silently.
TEST_CASE("clipboard: the OSC 52 size limit measures the sequence, not the text",
          "[clipboard]") {
    const OverSsh ssh;
    TerminalUi ui;
    const auto big = CopyToClipboard(std::string(90 * 1024, 'a'), &ui);
    CHECK(big.route == ClipboardResult::Route::kFailed);
    CHECK(ui.written.empty());

    const auto small = CopyToClipboard("hi", &ui);
    CHECK(small.route == ClipboardResult::Route::kTerminal);
    REQUIRE(ui.written.size() == 1);
    CHECK(ui.written[0] == Osc52Sequence("hi"));
    // Over SSH no command was tried: the refusal does not blame one.
    CHECK(big.detail.find("command") == std::string::npos);
}

TEST_CASE("clipboard: the OSC 52 size is known before the sequence is built", "[clipboard]") {
    for (const std::size_t n : {0, 1, 2, 3, 4, 5, 1000}) {
        CAPTURE(n);
        CHECK(minimal::client::chat_view::Osc52SequenceBytes(n) ==
              Osc52Sequence(std::string(n, 'a')).size());
    }
}

TEST_CASE("clipboard: over SSH no command is tried -- the clipboard is the terminal's",
          "[clipboard]") {
    CHECK(ClipboardCommands(EnvOf({{"SSH_CONNECTION", "1.2.3.4 5 6.7.8.9 22"},
                                   {"DISPLAY", ":0"},
                                   {"WAYLAND_DISPLAY", "wayland-0"}}))
              .empty());
    CHECK(ClipboardCommands(EnvOf({{"SSH_TTY", "/dev/pts/1"}})).empty());
#ifdef __APPLE__
    CHECK(ClipboardCommands(EnvOf({})) == std::vector<std::vector<std::string>>{{"pbcopy"}});
#else
    CHECK(ClipboardCommands(EnvOf({})).empty());
    const auto wayland = ClipboardCommands(EnvOf({{"WAYLAND_DISPLAY", "wayland-0"}}));
    REQUIRE(wayland.size() == 1);
    CHECK(wayland[0][0] == "wl-copy");
    CHECK(ClipboardCommands(EnvOf({{"DISPLAY", ":0"}})).front().front() == "xclip");
#endif
}

TEST_CASE("clipboard: a command gets the text on stdin and must exit 0", "[clipboard]") {
    const minimal::testing::TempDir tmp;
    const auto out = tmp.path() / "copied.txt";
    const std::string text = "first line\nsecond line\n";
    CHECK(RunClipboardCommand({"sh", "-c", "cat > " + out.string()}, text,
                              std::chrono::seconds(5)));
    std::ifstream in(out);
    std::stringstream read;
    read << in.rdbuf();
    CHECK(read.str() == text);

    CHECK_FALSE(RunClipboardCommand({"sh", "-c", "cat > /dev/null; exit 3"}, text,
                                    std::chrono::seconds(5)));
    CHECK_FALSE(RunClipboardCommand({"minimal-no-such-clipboard-command"}, text,
                                    std::chrono::seconds(5)));
    CHECK_FALSE(RunClipboardCommand({}, text, std::chrono::seconds(5)));
}

TEST_CASE("clipboard: a command that hangs is killed at the timeout", "[clipboard]") {
    const auto start = std::chrono::steady_clock::now();
    CHECK_FALSE(RunClipboardCommand({"sleep", "10"}, "x", std::chrono::milliseconds(100)));
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
}
