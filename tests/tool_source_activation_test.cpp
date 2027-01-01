#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

#include "minimal/agent/tool_source_activation.hpp"

using namespace std::chrono_literals;
using minimal::agent::ActivateToolSources;
using minimal::tools::ToolSource;
using minimal::tools::ToolSourceRegistry;

namespace {

class FakeSource : public ToolSource {
public:
    enum class Mode { kOk, kFail, kSilent, kThrow, kHang };
    explicit FakeSource(Mode mode, std::string hint = {}) : mode_(mode), hint_(std::move(hint)) {}
    std::vector<std::string> Members() const override { return {}; }
    std::vector<std::string> MembersFor(const nlohmann::json&) const override { return {}; }
    std::string ReconnectHint(const std::string&) const override { return hint_; }
    std::string GroupOf(const std::string& member) const override { return "group-" + member; }
    bool Activate(const std::string& member, std::string& error) override {
        switch (mode_) {
            case Mode::kOk: return true;
            case Mode::kFail: error = "refused " + member; return false;
            case Mode::kSilent: return false;
            case Mode::kThrow: throw std::runtime_error("boom");
            case Mode::kHang: std::this_thread::sleep_for(400ms); return true;
        }
        return false;
    }

private:
    Mode mode_;
    std::string hint_;
};

void Add(ToolSourceRegistry& registry, const std::string& name, FakeSource::Mode mode) {
    registry.Register(name, std::make_shared<FakeSource>(mode));
}

}  // namespace

TEST_CASE("ActivateToolSources reports groups and failures per member", "[session][tool_sources]") {
    ToolSourceRegistry registry;
    Add(registry, "ok", FakeSource::Mode::kOk);
    Add(registry, "bad", FakeSource::Mode::kFail);
    Add(registry, "throws", FakeSource::Mode::kThrow);
    const std::map<std::string, std::vector<std::string>> wanted{
        {"bad", {"b"}}, {"missing", {"m"}}, {"ok", {"a1", "a2"}}, {"throws", {"t"}}};

    const auto activation = ActivateToolSources(wanted, &registry, 2s);

    // A failed member's group stays active (it fills when the member comes
    // up); only a member with no loaded source has no group at all.
    REQUIRE(activation.groups ==
            std::vector<std::string>{"group-b", "group-a1", "group-a2", "group-t"});
    REQUIRE(activation.failures.size() == 3);
    CHECK(activation.failures[0].source_name == "bad");
    CHECK(activation.failures[0].message == "refused b");
    CHECK(activation.failures[1].source_name == "missing");
    CHECK(activation.failures[1].message.find("not available") != std::string::npos);
    CHECK(activation.failures[2].message == "boom");
}

TEST_CASE("a member refused without a reason is still reported with one",
          "[session][tool_sources][regression]") {
    ToolSourceRegistry registry;
    Add(registry, "quiet", FakeSource::Mode::kSilent);
    const auto activation = ActivateToolSources({{"quiet", {"q"}}}, &registry, 2s);
    REQUIRE(activation.failures.size() == 1);
    CHECK(activation.failures[0].message.find("no reason") != std::string::npos);
}

TEST_CASE("ActivateToolSources reports a member that misses the deadline, keeping its group",
          "[session][tool_sources]") {
    ToolSourceRegistry registry;
    Add(registry, "ok", FakeSource::Mode::kOk);
    Add(registry, "slow", FakeSource::Mode::kHang);
    const std::map<std::string, std::vector<std::string>> wanted{{"ok", {"a"}}, {"slow", {"s"}}};

    const auto started = std::chrono::steady_clock::now();
    const auto activation = ActivateToolSources(wanted, &registry, 100ms);

    CHECK(std::chrono::steady_clock::now() - started < 380ms);
    REQUIRE(activation.groups == std::vector<std::string>{"group-a", "group-s"});
    REQUIRE(activation.failures.size() == 1);
    CHECK(activation.failures[0].member == "s");
    CHECK(activation.failures[0].message.find("did not become ready") != std::string::npos);
    // No hint from this source: core adds none of its own.
    CHECK(activation.failures[0].message.find("(") == std::string::npos);
}

TEST_CASE("a failed member's message carries its source's reconnect hint",
          "[session][tool_sources]") {
    ToolSourceRegistry registry;
    registry.Register("slow", std::make_shared<FakeSource>(FakeSource::Mode::kHang,
                                                           "reconnect it with /fake"));
    registry.Register("bad", std::make_shared<FakeSource>(FakeSource::Mode::kFail,
                                                          "reconnect it with /fake"));
    const auto activation =
        ActivateToolSources({{"bad", {"b"}}, {"slow", {"s"}}}, &registry, 50ms);
    REQUIRE(activation.failures.size() == 2);
    CHECK(activation.failures[0].message == "refused b (reconnect it with /fake)");
    CHECK(activation.failures[1].message.find("(reconnect it with /fake)") != std::string::npos);
}

TEST_CASE("ActivateToolSources with no registry fails every named member",
          "[session][tool_sources]") {
    const auto activation = ActivateToolSources({{"mcp", {"x", "y"}}}, nullptr, 1s);
    CHECK(activation.groups.empty());
    CHECK(activation.failures.size() == 2);
}

namespace {

// A source whose naming calls throw: plugin code like Activate.
class ThrowingNamesSource : public ToolSource {
public:
    explicit ThrowingNamesSource(bool group_throws) : group_throws_(group_throws) {}
    std::vector<std::string> Members() const override { return {}; }
    std::vector<std::string> MembersFor(const nlohmann::json&) const override { return {}; }
    std::string ReconnectHint(const std::string&) const override {
        throw std::runtime_error("no hint");
    }
    std::string GroupOf(const std::string& member) const override {
        if (group_throws_) throw std::runtime_error("no group");
        return "group-" + member;
    }
    bool Activate(const std::string&, std::string& error) override {
        error = "refused";
        return false;
    }

private:
    bool group_throws_;
};

}  // namespace

TEST_CASE("a source whose hint or group throws fails only that member",
          "[session][tool_sources][regression]") {
    ToolSourceRegistry registry;
    Add(registry, "ok", FakeSource::Mode::kOk);
    registry.Register("nohint", std::make_shared<ThrowingNamesSource>(false));
    registry.Register("nogroup", std::make_shared<ThrowingNamesSource>(true));

    minimal::agent::ToolSourceActivation activation;
    REQUIRE_NOTHROW(activation = ActivateToolSources(
                        {{"nogroup", {"g"}}, {"nohint", {"h"}}, {"ok", {"a"}}}, &registry, 2s));

    CHECK(activation.groups == std::vector<std::string>{"group-h", "group-a"});
    REQUIRE(activation.failures.size() == 2);
    CHECK(activation.failures[0].member == "g");
    CHECK(activation.failures[0].message.find("group") != std::string::npos);
    CHECK(activation.failures[1].member == "h");
    CHECK(activation.failures[1].message == "refused");
}

TEST_CASE("a deadline under a second is named in milliseconds", "[session][tool_sources]") {
    ToolSourceRegistry registry;
    Add(registry, "slow", FakeSource::Mode::kHang);
    const auto activation = ActivateToolSources({{"slow", {"s"}}}, &registry, 50ms);
    REQUIRE(activation.failures.size() == 1);
    CHECK(activation.failures[0].message.find("within 50ms") != std::string::npos);
}
