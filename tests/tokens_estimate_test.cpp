// tokens-estimate: the "estimate" counter -- serialized bytes over
// bytes_per_token -- and its config.

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "estimate_counter.hpp"
#include "minimal/common/config_reader.hpp"

using namespace minimal;
using namespace minimal::tokens_estimate;

namespace {

llm::Message UserText(std::string text) {
    return llm::Message{llm::Role::User, {llm::TextBlock{std::move(text)}}};
}

std::int64_t Count(const EstimateCounter& counter, const std::optional<std::string>& system,
                   std::span<const llm::ToolDefinition> tools,
                   std::span<const llm::Message> messages) {
    const llm::ProviderConfig connection;
    const nlohmann::json parameters = nlohmann::json::object();
    const llm::TokenCountInput input{"openai", connection, parameters, system, tools, messages,
                                     {},       {}};
    return counter.Count(input).value();
}

}  // namespace

TEST_CASE("the estimate is bytes over bytes_per_token, and additive", "[tokens_estimate]") {
    const EstimateCounter counter{EstimateConfig{}};
    CHECK(counter.Basis() == llm::CountBasis::Additive);
    const std::vector<llm::Message> messages{UserText(std::string(400, 'x')),
                                             UserText(std::string(40, 'y'))};
    CHECK(Count(counter, std::nullopt, {}, messages) == 110);
    const std::optional<std::string> system = std::string(80, 's');
    CHECK(Count(counter, system, {}, {}) == 20);

    const EstimateCounter dense{EstimateConfig{.bytes_per_token = 2}};
    CHECK(Count(dense, std::nullopt, {}, messages) == 220);

    // Rounded up: a short message is not nothing, and per-message counts do
    // not sum short of the whole.
    const std::vector<llm::Message> short_one{UserText("ok")};
    CHECK(Count(counter, std::nullopt, {}, short_one) == 1);
    const std::vector<llm::Message> odd{UserText(std::string(5, 'z'))};
    CHECK(Count(counter, std::nullopt, {}, odd) == 2);
}

TEST_CASE("the estimate sizes tool definitions and tool inputs as JSON", "[tokens_estimate]") {
    const std::vector<llm::ToolDefinition> tools{
        llm::ToolDefinition{"read", "reads", nlohmann::json{{"type", "object"}}}};
    // name 4 + description 5 + {"type":"object"} sized 2 + (4 + 4) + 8
    CHECK(EstimateBytes(std::nullopt, tools, {}) == 4 + 5 + 18);
    CHECK(JsonSizeEstimate(nlohmann::json{1, true, nullptr}) == 2 + (8 + 1) + (4 + 1) + (4 + 1));

    llm::Message call{llm::Role::Assistant,
                      {llm::ToolUseBlock{.id = "c1", .name = "read", .input = {{"path", "a"}}}}};
    // name 4 + {"path":"a"} sized 2 + (4 + 4) + 3
    CHECK(EstimateBytes(std::nullopt, {}, std::span(&call, 1)) == 4 + 13);
}

TEST_CASE("the estimate counts a thinking block's provider data", "[tokens_estimate]") {
    // It goes back to the model beside the text (OpenRouter's
    // reasoning_details), and encrypted reasoning has no text at all: left
    // out, a long tool loop could miss the compaction trigger.
    llm::ThinkingBlock sealed{""};
    sealed.provider_data = std::string(4000, 'd');
    llm::Message message;
    message.role = llm::Role::Assistant;
    message.content.push_back(sealed);
    CHECK(EstimateBytes(std::nullopt, {}, std::span(&message, 1)) == 4000);
}

TEST_CASE("tokens-estimate's config: bytes_per_token, bounded", "[tokens_estimate][config]") {
    CHECK(ParseEstimateConfig(nlohmann::json::object()).bytes_per_token == kDefaultBytesPerToken);
    CHECK(ParseEstimateConfig(nlohmann::json{{"bytes_per_token", 3}}).bytes_per_token == 3);
    CHECK_THROWS_AS(ParseEstimateConfig(nlohmann::json{{"bytes_per_token", 0}}), config::ConfigError);
    CHECK_THROWS_AS(ParseEstimateConfig(nlohmann::json{{"bytes_per_token", kMaxBytesPerToken + 1}}),
                    config::ConfigError);
    CHECK_THROWS_AS(ParseEstimateConfig(nlohmann::json{{"ratio", 4}}), config::ConfigError);
}
