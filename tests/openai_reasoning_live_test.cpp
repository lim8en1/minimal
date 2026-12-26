// Live reasoning-replay test. Opt-in, because it needs a running llama.cpp
// llama-server: set MINIMAL_LLM_BASE_URL (e.g. http://localhost:8000/v1) and
// the case posts a conversation built by the REAL request builder to the
// server's /apply-template, which renders the prompt the model would see.
// MINIMAL_LLM_MODEL names the model, and is required too: its chat template
// must keep an older turn's reasoning, and some (Qwen3-style, or a model
// without thinking) drop everything before the latest user message -- the
// template's choice, not a lost field, so no model can be picked blind.
// Either unset (the default, and CI), it skips. The offline openai_reasoning
// tests pin the same body against fixtures.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/net/http_client.hpp"
#include "openai_request.hpp"

using namespace minimal;

namespace {

// <url> without its trailing slash and /v1: llama-server's own endpoints
// live at the root.
std::string ServerRoot(std::string url) {
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.size() >= 3 && url.compare(url.size() - 3, 3, "/v1") == 0) url.resize(url.size() - 3);
    return url;
}

nlohmann::json Post(const std::string& url, const std::string& body) {
    net::HttpRequest request;
    request.url = url;
    request.headers.push_back({"Content-Type", "application/json"});
    // A router-mode server loads the model on first use.
    request.request_timeout = std::chrono::minutes(5);
    request.body = body;
    const net::HttpResponse response = net::HttpClient{}.Post(request);
    INFO(url << " -> HTTP " << response.status << ": " << response.body.substr(0, 500));
    REQUIRE(response.status == 200);
    return nlohmann::json::parse(response.body);
}

}  // namespace

TEST_CASE("an older turn's reasoning reaches a live llama.cpp chat template",
          "[openai_reasoning][live]") {
    const char* base_url = std::getenv("MINIMAL_LLM_BASE_URL");
    if (base_url == nullptr || std::string(base_url).empty()) {
        SKIP("MINIMAL_LLM_BASE_URL not set -- no live backend to talk to");
    }
    const char* named = std::getenv("MINIMAL_LLM_MODEL");
    if (named == nullptr || std::string(named).empty()) {
        SKIP("MINIMAL_LLM_MODEL not set -- name a model whose chat template keeps an older "
             "turn's reasoning");
    }
    const std::string root = ServerRoot(base_url);
    const std::string model = named;
    INFO("model: " << model);

    // The older assistant turn -- before the latest user message, where
    // templates differ -- carries the marker as reasoning this model wrote.
    llm::ThinkingBlock thought{"BANANA42 is the marker", std::nullopt};
    thought.producer = model;
    std::vector<llm::Message> messages = {
        llm::Message{llm::Role::User, {llm::TextBlock{"What is 2+2?"}}},
        llm::Message{llm::Role::Assistant, {thought, llm::TextBlock{"4"}}},
        llm::Message{llm::Role::User, {llm::TextBlock{"And 3+3?"}}},
    };
    llm::ChatRequest request;
    request.model = model;
    request.messages = messages;

    const auto prompt_of = [&](bool replay) {
        const std::string body = provider_openai::BuildRequestBody(
            request, /*stream=*/false, "max_tokens", provider_openai::GenericDialect(), replay);
        return Post(root + "/apply-template", body).at("prompt").get<std::string>();
    };
    const std::string replayed = prompt_of(true);
    INFO("prompt: " << replayed);
    CHECK(replayed.find("BANANA42") != std::string::npos);
    // And it is our field doing it: without the replay the word is gone.
    CHECK(prompt_of(false).find("BANANA42") == std::string::npos);
}
