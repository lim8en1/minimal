#pragma once

// What a local decision server serves, asked the OpenAI way: the config
// check's hint for the usual cause of a 4xx from a router (a model it does
// not serve). decision-advisor's own -- no other plugin asks this question.

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace minimal::decision_advisor {

// The model ids an OpenAI-compatible API lists (GET <base>/models), or
// nullopt with `problem` set.
std::optional<std::vector<std::string>> ListOpenAiModels(const std::string& base_url,
                                                         const std::string& bearer,
                                                         std::chrono::milliseconds timeout,
                                                         const std::function<bool()>& cancelled,
                                                         std::string& problem);

// Where an endpoint's server lists its models from: the endpoint less its
// path's last segment (and any trailing slash), never less than its scheme
// and authority -- "http://h:8080/v1/x" is "http://h:8080/v1", and
// "http://h:8080/" is "http://h:8080".
std::string ModelsBaseOf(const std::string& endpoint);

// Why `model` is not among `served` ("not served here (it serves: a, b, …)"),
// or nullopt when it is.
std::optional<std::string> ModelNotServed(const std::string& model,
                                          const std::vector<std::string>& served);

}  // namespace minimal::decision_advisor
