// provider-openai's whole chat request body, byte for byte, against checked-in
// files (tests/data/openai_request/). The focused tests elsewhere parse the
// body and check one field each; these catch what they cannot -- a field
// moved, a key renamed, escaping changed, a marker or replayed field landing
// somewhere else -- anything that changes the bytes a backend (and its prompt
// cache) sees.
//
// A failure means the wire changed. If the change is deliberate, regenerate
// the files and review the diff before committing it:
//
//   MINIMAL_UPDATE_GOLDEN=1 build/tests/minimal_tests "[openai_request_golden]"
//   git diff tests/data/openai_request/
//
// Each file is the body exactly, plus one trailing newline (so the file is a
// well-formed text file); the comparison strips only that newline.
//
// The files are checked in, so the fixture is synthetic throughout: a fake
// model, fake ids, a pinned fake session id, no key, no real host, user or
// path. Only the body is stored -- headers (the key's Authorization) never
// are -- and a guard below fails on anything shaped like a secret or a
// machine-specific detail.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "openai-openrouter/openrouter_dialect.hpp"
#include "openai_request.hpp"

using namespace minimal;
using namespace minimal::provider_openai;

namespace {

constexpr const char* kModel = "test-model";

std::filesystem::path GoldenDir() {
    return std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "openai_request";
}

std::filesystem::path GoldenPath(const std::string& name) {
    return GoldenDir() / (name + ".json");
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

llm::ThinkingBlock Thought(std::string text, std::optional<std::string> data = std::nullopt) {
    llm::ThinkingBlock block{std::move(text), std::nullopt};
    block.producer = kModel;
    block.provider_data = std::move(data);
    return block;
}

// One tool round with everything a real turn carries: a system prompt, the
// user's ask, the model's reasoning, text and tool call, and the result. The
// text has characters the builder escapes (quotes, a newline, a backslash, a
// tab) and some it must pass through as UTF-8.
struct Conversation {
    std::vector<llm::Message> messages;
    llm::ChatRequest request;

    explicit Conversation(llm::ThinkingBlock thought) {
        llm::ToolUseBlock call{"call_1", "read", {{"path", "notes/a.txt"}, {"limit", 40}}};
        llm::ToolResultBlock result;
        result.tool_use_id = "call_1";
        result.content = {llm::TextBlock{"line 1: \"quoted\"\n\tline 2: C:\\tmp — café"}};
        messages = {
            llm::Message{llm::Role::User, {llm::TextBlock{"What does notes/a.txt say?"}}},
            llm::Message{llm::Role::Assistant,
                         {std::move(thought), llm::TextBlock{"Reading it."}, std::move(call)}},
            llm::Message{llm::Role::User, {std::move(result)}},
        };
        request.system = "You are a careful assistant.\nAnswer briefly.";
        request.messages = messages;
        request.model = kModel;
        request.max_tokens = 1024;
        llm::ToolDefinition read;
        read.name = "read";
        read.description = "Read a file.";
        read.input_schema = {
            {"type", "object"},
            {"properties",
             {{"path", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}}},
            {"required", nlohmann::json::array({"path"})}};
        request.tools = {std::move(read)};
        request.parameters = {{"temperature", 0.2}};
    }
    Conversation(const Conversation&) = delete;
    Conversation& operator=(const Conversation&) = delete;
};

// "" when equal; else where they part, with a little of each side around it.
std::string Difference(const std::string& expected, const std::string& actual) {
    if (expected == actual) return "";
    const auto parted = std::mismatch(expected.begin(), expected.end(), actual.begin(),
                                      actual.end());
    const auto at = static_cast<std::size_t>(parted.first - expected.begin());
    // Short enough that each excerpt stays on one line of Catch's 80-column
    // report, so the caret lands under the first differing byte.
    constexpr std::size_t kContext = 24;
    const std::size_t from = at > kContext ? at - kContext : 0;
    std::ostringstream out;
    out << "bodies differ at byte " << at << " (expected " << expected.size() << " bytes, got "
        << actual.size() << ")\n"
        << "  expected: ..." << expected.substr(from, 2 * kContext) << "...\n"
        << "  actual:   ..." << actual.substr(from, 2 * kContext) << "...\n"
        << "  " << std::string(std::string("expected: ...").size() + (at - from), ' ') << "^";
    return out.str();
}

void CheckGolden(const std::string& name, const std::string& body) {
    const auto path = GoldenPath(name);
    if (std::getenv("MINIMAL_UPDATE_GOLDEN") != nullptr) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << body << '\n';
        WARN("rewrote " << path.string() << " -- review the diff before committing it");
        return;
    }
    INFO("golden file: " << path.string());
    REQUIRE(std::filesystem::is_regular_file(path));
    std::string expected = ReadAll(path);
    REQUIRE(!expected.empty());
    REQUIRE(expected.back() == '\n');
    expected.pop_back();
    // The body is valid JSON before anything else: a broken file and a broken
    // builder read differently.
    CHECK_NOTHROW(nlohmann::json::parse(body));
    const std::string difference = Difference(expected, body);
    INFO(difference);
    CHECK(difference.empty());
}

}  // namespace

TEST_CASE("golden: the generic host's body, no dialect, no replay",
          "[openai_request_golden][openai_request]") {
    // The plain protocol: what any OpenAI-compatible server reads.
    Conversation conversation(Thought("The user wants the file; read it first."));
    CheckGolden("generic", BuildRequestBody(conversation.request, /*stream=*/true, "max_tokens",
                                            GenericDialect(), /*replay_reasoning=*/false));
}

TEST_CASE("golden: the generic host replays reasoning_content",
          "[openai_request_golden][openai_request][openai_reasoning]") {
    Conversation conversation(Thought("The user wants the file; read it first."));
    CheckGolden("generic_reasoning_content",
                BuildRequestBody(conversation.request, /*stream=*/true, "max_tokens",
                                 GenericDialect(), /*replay_reasoning=*/true));
}

TEST_CASE("golden: openrouter -- cache markers, session_id, replayed reasoning and details",
          "[openai_request_golden][openai_request][openai_openrouter]") {
    const openai_openrouter::OpenRouterDialect dialect;
    Conversation conversation(Thought(
        "The user wants the file; read it first.",
        R"([{"type":"reasoning.text","text":"The user wants the file; read it first.","signature":"sig_1","index":0}])"));
    // Pinned: the agent loop stamps a real session's id here.
    conversation.request.session_id = "test-session-1";
    conversation.request.parameters = {
        {"temperature", 0.2}, {"cache_control", true}, {"cache_ttl", "1h"}};
    CheckGolden("openrouter", BuildRequestBody(conversation.request, /*stream=*/true,
                                               "max_tokens", dialect, /*replay_reasoning=*/true));
}

TEST_CASE("golden: the checked-in bodies hold nothing sensitive",
          "[openai_request_golden]") {
    // Secret shapes and machine-specific detail a fixture must never pick up
    // (a pasted real request, a regenerated file from a live session).
    const std::vector<std::pair<const char*, std::regex>> forbidden = {
        {"an OpenAI-style key", std::regex("sk-")},
        {"a bearer token other than the placeholder", std::regex("Bearer (?!<redacted>)")},
        {"an auth header", std::regex("Authorization|X-Subscription-Token|api[_-]?key",
                                      std::regex::icase)},
        {"a GitHub token", std::regex("gh[pousr]_|github_pat_")},
        {"an AWS key id", std::regex("AKIA[0-9A-Z]{12}")},
        {"a Slack token", std::regex("xox[abposr]-")},
        {"a JWT", std::regex("eyJ[A-Za-z0-9_-]{8,}")},
        {"a PEM block", std::regex("-----BEGIN")},
        {"a secret reference", std::regex("secret:|env:")},
        {"a home path", std::regex("/Users/|/home/|~/")},
        {"a tailnet name", std::regex("\\.ts\\.net")},
        {"a tailnet or private address",
         std::regex("\\b(100\\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])|10|192\\.168|127)\\.[0-9]+\\.")},
        {"a URL off example.com", std::regex("https?://(?!([a-z0-9-]+\\.)*example\\.com)")},
    };
    std::size_t files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(GoldenDir())) {
        ++files;
        const std::string text = ReadAll(entry.path());
        for (const auto& [what, pattern] : forbidden) {
            INFO(entry.path().filename().string() << ": " << what);
            CHECK_FALSE(std::regex_search(text, pattern));
        }
    }
    CHECK(files == 3);
}
