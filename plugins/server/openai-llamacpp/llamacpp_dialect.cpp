#include "llamacpp_dialect.hpp"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <stdexcept>
#include <string>

#include "minimal/llm/json_depth.hpp"

namespace minimal::openai_llamacpp {

using nlohmann::json;

namespace {

// Positive integers only: a fractional or non-positive window is a misparse,
// and compaction against it would fire every turn. Such a value is skipped,
// so the next source answers.
std::optional<std::int64_t> PositiveInteger(const json& object, const char* key) {
    if (!object.is_object()) return std::nullopt;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return std::nullopt;
    const std::int64_t value = it->get<std::int64_t>();
    if (value <= 0) return std::nullopt;
    return value;
}

// The command line a router lists a model with (status.args); empty for a
// single-model server's row, or one of another shape.
const json* RouterArgs(const json& row) {
    if (!row.is_object()) return nullptr;
    const auto status = row.find("status");
    if (status == row.end() || !status->is_object()) return nullptr;
    const auto args = status->find("args");
    if (args == status->end() || !args->is_array()) return nullptr;
    return &*args;
}

// The value of the LAST of `names` on the command line (llama.cpp's parser
// lets a later one win), or nullopt when none is there with a value.
std::optional<std::string> ArgValue(const json& args, std::initializer_list<std::string_view> names) {
    std::optional<std::string> value;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (!args[i].is_string() || !args[i + 1].is_string()) continue;
        const std::string& arg = args[i].get_ref<const std::string&>();
        if (std::find(names.begin(), names.end(), arg) != names.end()) {
            value = args[i + 1].get<std::string>();
        }
    }
    return value;
}

bool EndsWithNoCase(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) return false;
    return std::equal(suffix.begin(), suffix.end(), text.end() - static_cast<std::ptrdiff_t>(suffix.size()),
                      [](char a, char b) {
                          return std::tolower(static_cast<unsigned char>(a)) ==
                                 std::tolower(static_cast<unsigned char>(b));
                      });
}

// A split model's shard label, "-00001-of-00003": every shard names one model.
std::string WithoutShard(std::string name) {
    static constexpr std::string_view kOf = "-of-";
    const auto of = name.rfind(kOf);
    if (of == std::string::npos) return name;
    const auto digits = [&](std::size_t from, std::size_t to) {
        return to > from && std::all_of(name.begin() + static_cast<std::ptrdiff_t>(from),
                                        name.begin() + static_cast<std::ptrdiff_t>(to),
                                        [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    const auto dash = name.rfind('-', of == 0 ? 0 : of - 1);
    if (dash == std::string::npos || !digits(dash + 1, of) ||
        !digits(of + kOf.size(), name.size())) {
        return name;
    }
    name.erase(dash);
    return name;
}

// A model file's base name: the directory, the .gguf extension and a shard
// label off. Empty when nothing is left.
std::string FileBaseName(const std::string& path) {
    const auto slash = path.find_last_of("/\\");
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    static constexpr std::string_view kGguf = ".gguf";
    if (EndsWithNoCase(name, kGguf)) name.resize(name.size() - kGguf.size());
    return WithoutShard(std::move(name));
}

// What llama.cpp reads as on and off (common/arg.cpp is_truthy / is_falsey).
bool Falsey(const std::string& value) {
    return value == "off" || value == "disabled" || value == "0" || value == "false";
}

// Whether the last of `on` / `off` on the command line is `off`.
bool SwitchedOff(const json& args, std::string_view on, std::string_view off) {
    bool switched_off = false;
    for (const auto& arg : args) {
        if (!arg.is_string()) continue;
        const std::string& text = arg.get_ref<const std::string&>();
        if (text == on) switched_off = false;
        if (text == off) switched_off = true;
    }
    return switched_off;
}

// The operator settled reasoning on the command line: thinking off, one
// effort for every request, or a chat template of their own -- which is not
// the one any catalog read upstream -- or none run as Jinja, which reads no
// template kwargs. Read only from the row's own command line; a setting in
// the server's environment is invisible here.
bool OperatorSetsReasoning(const json& args) {
    if (ArgValue(args, {"--chat-template", "--chat-template-file"})) return true;
    if (SwitchedOff(args, "--jinja", "--no-jinja")) return true;
    if (const auto reasoning = ArgValue(args, {"-rea", "--reasoning"}); reasoning && Falsey(*reasoning)) {
        return true;
    }
    if (const auto effort = ArgValue(args, {"--reasoning-effort"}); effort && *effort != "default") {
        return true;
    }
    // The older spelling, which llama.cpp still honours.
    const auto kwargs_text = ArgValue(args, {"--chat-template-kwargs"});
    if (!kwargs_text || !llm::JsonDepthWithinLimit(*kwargs_text)) return false;
    const json kwargs = json::parse(*kwargs_text, nullptr, /*allow_exceptions=*/false);
    if (!kwargs.is_object()) return false;
    const auto thinking = kwargs.find("enable_thinking");
    if (thinking != kwargs.end() && thinking->is_boolean() && !thinking->get<bool>()) return true;
    const auto effort = kwargs.find("reasoning_effort");
    return effort != kwargs.end() && effort->is_string();
}

}  // namespace

std::optional<std::int64_t> LlamaCppDialect::ContextWindow(const json& row) const {
    // What one request may use, most specific first. A router lists
    // context_length for every model, loaded or not, from its --ctx-size and
    // already divided among its --parallel slots. A loaded model's meta.n_ctx
    // is the context it was started with (a single-model server lists only
    // meta). meta.n_ctx_train is what the model was trained on, often far
    // more than the server allocated: the last resort, never ahead of the
    // others, or compaction fires too late and requests overflow.
    if (const auto window = PositiveInteger(row, "context_length")) return window;
    const auto meta = row.find("meta");
    if (meta == row.end()) return std::nullopt;
    for (const char* key : {"n_ctx", "n_ctx_train"}) {
        if (const auto window = PositiveInteger(*meta, key)) return window;
    }
    return std::nullopt;
}

std::string LlamaCppDialect::Artifact(const json& row) const {
    if (const json* args = RouterArgs(row)) {
        // The file the router runs wins: a --hf-repo download is run from a
        // local file too, and the file names the exact weights.
        if (const auto model = ArgValue(*args, {"-m", "--model"})) {
            if (std::string name = FileBaseName(*model); !name.empty()) return name;
        }
        if (const auto repo = ArgValue(*args, {"-hf", "-hfr", "--hf-repo"})) {
            // "<user>/<model>[:quant]": the quant selector is llama.cpp's.
            return repo->substr(0, repo->find(':'));
        }
        return {};
    }
    // A single-model server without --alias lists the model file as its id.
    if (!row.is_object()) return {};
    const auto id = row.find("id");
    if (id == row.end() || !id->is_string()) return {};
    const std::string& text = id->get_ref<const std::string&>();
    if (!EndsWithNoCase(text, ".gguf")) return {};
    return FileBaseName(text);
}

std::optional<std::vector<std::string>> LlamaCppDialect::EffortLadder(const json& metadata) const {
    // The operator's setting outranks any catalog's ladder: no rungs. A row
    // that says nothing leaves the ladder to the metadata catalogs.
    const json* args = RouterArgs(metadata);
    if (args != nullptr && OperatorSetsReasoning(*args)) return std::vector<std::string>{};
    return std::nullopt;
}

std::optional<json> LlamaCppDialect::EffortParameters(const std::string& word,
                                                      const json& metadata) const {
    (void)metadata;
    // The template reads reasoning_effort as given: no rung is folded into
    // another. "none" is thinking off -- enable_thinking false, which every
    // llama-server since the template kwargs (mid-2025) passes to the
    // template; a newer one reads reasoning_effort "none" the same way, and
    // passes it on to a template whose own levels include it.
    if (word == "none") {
        return json{{"reasoning_effort", "none"},
                    {"chat_template_kwargs", json{{"enable_thinking", false}}}};
    }
    return json{{"reasoning_effort", word}};
}

namespace {

// llama-server's own endpoints sit at the server's root; an entry's base_url
// is the OpenAI-compatible one under it ("http://host:8080/v1").
std::string ServerRoot(std::string base_url) {
    while (!base_url.empty() && base_url.back() == '/') base_url.pop_back();
    constexpr std::string_view kOpenAiPath = "/v1";
    // A path's, never the host's ("http://v1"): something past the scheme's
    // "//" precedes it.
    const std::size_t authority = base_url.find("://");
    const std::size_t path_start = authority == std::string::npos ? 0 : authority + 3;
    if (base_url.size() > path_start + kOpenAiPath.size() &&
        std::string_view(base_url).substr(base_url.size() - kOpenAiPath.size()) == kOpenAiPath) {
        base_url.resize(base_url.size() - kOpenAiPath.size());
    }
    return base_url;
}

json ParseReply(const std::string& body, std::string_view endpoint) {
    json doc = llm::JsonDepthWithinLimit(body) ? json::parse(body, nullptr, false) : json();
    if (!doc.is_object()) {
        throw std::runtime_error(std::string(endpoint) + ": response is not a JSON object");
    }
    return doc;
}

}  // namespace

std::optional<std::int64_t> LlamaCppDialect::CountTokens(
    const llm::ProviderConfig& config, const std::string& chat_body,
    const ext::provider_openai::CountPost& post) const {
    const std::string root = ServerRoot(config.base_url);
    // The prompt the chat template renders from this very body -- tools,
    // reasoning and all -- then its tokens, tokenized as the server
    // tokenizes a chat prompt: the template's special tokens parsed as such,
    // and the model's own added (a BOS the vocabulary asks for).
    const json rendered = ParseReply(post(root + "/apply-template", chat_body), "apply-template");
    const auto prompt = rendered.find("prompt");
    if (prompt == rendered.end() || !prompt->is_string()) {
        throw std::runtime_error("apply-template: response carries no prompt");
    }
    json tokenize = {{"content", *prompt}, {"add_special", true}, {"parse_special", true}};
    // A router picks the model by the body's, as it does for a chat request.
    if (!config.model_name.empty()) tokenize["model"] = config.model_name;
    const json tokens = ParseReply(post(root + "/tokenize", tokenize.dump()), "tokenize");
    const auto list = tokens.find("tokens");
    if (list == tokens.end() || !list->is_array()) {
        throw std::runtime_error("tokenize: response carries no tokens");
    }
    return static_cast<std::int64_t>(list->size());
}

}  // namespace minimal::openai_llamacpp
