#include "hf_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "hf_repo.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/http_status.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/llm/json_depth.hpp"
#include "policy.hpp"

namespace minimal::metadata_huggingface {

using nlohmann::json;

namespace {

// Bumped when the stored shape changes: an older file is then discarded,
// not misread.
constexpr int kStoreVersion = 1;  // NOLINT(readability-magic-numbers) -- an identifier, not a limit

std::string Lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The API's answer that a repository is not there for us: unknown (an
// unknown or private repository answers 401 without a token), closed, gone.
// Any other status but success is trouble worth trying again after.
bool Gone(int status) {
    return status == common::kHttpUnauthorized || status == common::kHttpForbidden ||
           status == common::kHttpNotFound || status == common::kHttpGone;
}

json ParseBody(const std::string& body) {
    if (!llm::JsonDepthWithinLimit(body)) throw std::runtime_error("a response nested too deeply");
    try {
        return json::parse(body);
    } catch (const json::exception&) {
        throw std::runtime_error("a response that is not JSON");
    }
}

// A stored validator goes back as a request header, which the transport
// refuses with a control character in it: a damaged one is dropped instead.
std::string CleanValidator(const json& stored, const char* key) {
    const auto it = stored.find(key);
    if (it == stored.end() || !it->is_string()) return {};
    std::string value = it->get<std::string>();
    for (const unsigned char c : value) {
        if (c < 0x20 || c == 0x7f) return {};  // NOLINT(readability-magic-numbers) -- C0 and DEL
    }
    return value;
}

// One stored entry, read back. Throws on one of the wrong shape.
StoredAnswer StoredAnswerOf(const json& entry, std::int64_t now) {
    if (!entry.is_object()) throw std::runtime_error("not an object");
    StoredAnswer answer;
    answer.name = entry.value("name", std::string());
    answer.repo = entry.value("repo", std::string());
    if (!answer.repo.empty() && !IsRepoId(answer.repo)) throw std::runtime_error("a bad repository");
    answer.etag = CleanValidator(entry, "etag");
    answer.fetched_at = entry.value("fetched_at", std::int64_t{0});
    // A time in the future (a clock set back) would keep it fresh until the
    // clock caught up: it reads as ancient instead.
    if (answer.fetched_at > now) answer.fetched_at = 0;
    // Facts belong to a repository's template: none without one.
    if (answer.repo.empty()) return answer;
    answer.thinking_toggle = entry.value("thinking_toggle", false);
    answer.efforts = entry.value("efforts", std::vector<std::string>{});
    return answer;
}

std::optional<llm::MetadataAnswer> AnswerOf(const StoredAnswer& stored) {
    if (!stored.thinking_toggle && stored.efforts.empty()) return std::nullopt;
    llm::MetadataAnswer answer;
    answer.efforts = stored.efforts;
    answer.thinking_toggle = stored.thinking_toggle;
    return answer;
}

std::string Describe(const StoredAnswer& answer, const TemplateFacts& facts) {
    std::string text;
    const auto add = [&](const std::string& part) { text += (text.empty() ? "" : ", ") + part; };
    if (facts.thinking_toggle) add("thinking can be switched off");
    if (!facts.efforts.empty()) {
        std::string efforts;
        for (const auto& effort : facts.efforts) efforts += (efforts.empty() ? "" : "/") + effort;
        add("efforts " + efforts);
    }
    if (text.empty()) add("no reasoning settings its template tells apart");
    if (facts.renders_reasoning) add("renders reasoning");
    if (facts.renders_tool_calls) add("renders tool calls");
    return "'" + answer.name + "' is " + answer.repo + ": " + text;
}

}  // namespace

Fetcher HttpFetcher(std::chrono::milliseconds timeout) {
    return [timeout](const std::string& url, const net::HttpValidators& stored,
                     const std::function<bool()>& stop) {
        net::HttpRequest request;
        request.url = url;
        request.request_timeout = timeout;
        request.max_response_bytes = kMaxResponseBytes;
        request.should_abort = stop;
        // The API sends an ETag for a model's info: an unchanged one is a 304.
        request.validators = stored;
        net::HttpResponse response = net::HttpClient{}.Get(request);
        return Fetched{response.status, std::move(response.body), response.validators()};
    };
}

std::int64_t SystemNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

HuggingFaceCatalog::HuggingFaceCatalog(Settings settings, std::filesystem::path store_file,
                                       Fetcher fetch, Clock now)
    : settings_(settings),
      store_file_(std::move(store_file)),
      fetch_(std::move(fetch)),
      now_(std::move(now)) {}

HuggingFaceCatalog::~HuggingFaceCatalog() { Shutdown(); }

void HuggingFaceCatalog::Shutdown() {
    stopping_ = true;
    // Every request holds fetch_mutex_: taking it waits the one in flight
    // out (stopping_ has abandoned it), and any later one sees stopping_
    // before it starts. Nothing touches the stored file after this.
    const std::lock_guard<std::mutex> fetch_lock(fetch_mutex_);
}

bool HuggingFaceCatalog::Fresh(const StoredAnswer& answer) const {
    const std::int64_t interval =
        std::chrono::duration_cast<std::chrono::seconds>(settings_.refresh_interval).count();
    // A time ahead of the clock (the clock set back) is no age at all: the
    // answer is checked, not kept until the clock catches up.
    const std::int64_t age = now_() - answer.fetched_at;
    return age >= 0 && age < interval;
}

bool HuggingFaceCatalog::BackingOffLocked() const {
    if (!failed_at_) return false;
    const std::int64_t since = now_() - *failed_at_;
    return since >= 0 && since < kRetryAfterFailure.count();
}

llm::MetadataResult HuggingFaceCatalog::Lookup(const llm::MetadataQuery& query,
                                               llm::MetadataMatch match) const {
    (void)match;  // a repository is matched by its exact name, always
    // Without a hint there is nothing to look up: a final miss, no request.
    if (query.artifact.empty()) return {};
    const std::optional<std::string> name = UpstreamName(query.artifact);
    if (!name) return {};
    const std::string key = Lowercase(*name);

    // What is stored answers when it is fresh, or when the network is not to
    // be asked (shutting down, backing off) -- however old.
    const auto held = [&]() -> std::optional<llm::MetadataResult> {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!loaded_ && !stopping_) {
            loaded_ = true;
            LoadStoredLocked();
        }
        const auto it = answers_.find(key);
        if (it != answers_.end() && (Fresh(it->second) || stopping_ || BackingOffLocked())) {
            return llm::MetadataResult{AnswerOf(it->second), false};
        }
        if (stopping_ || BackingOffLocked()) return llm::MetadataResult{std::nullopt, true};
        return std::nullopt;
    };
    if (auto result = held()) return *result;

    std::lock_guard<std::mutex> fetch_lock(fetch_mutex_);
    // A lookup that waited here finds what the one before it stored, or its
    // failure's back-off.
    if (auto result = held()) return *result;
    std::optional<StoredAnswer> previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = answers_.find(key); it != answers_.end()) previous = it->second;
    }
    StoredAnswer fresh;
    std::string error;
    try {
        fresh = Resolve(*name, previous ? &*previous : nullptr);
    } catch (const std::exception& failure) {
        error = failure.what();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // Abandoned by shutdown: nothing is stored or published.
    if (stopping_) return {previous ? AnswerOf(*previous) : std::nullopt, !previous};
    if (!error.empty()) {
        failed_at_ = now_();
        if (!failure_logged_) {
            failure_logged_ = true;
            common::DefaultLogger().warn(
                "{}: asking Hugging Face failed ({}); {} for {} minutes", kPluginName, error,
                "answering from stored answers only",
                std::chrono::duration_cast<std::chrono::minutes>(kRetryAfterFailure).count());
        }
        return {previous ? AnswerOf(*previous) : std::nullopt, !previous};
    }
    failed_at_.reset();
    failure_logged_ = false;
    answers_.insert_or_assign(key, fresh);
    StoreLocked();
    return {AnswerOf(fresh), false};
}

Fetched HuggingFaceCatalog::Get(const std::string& url, const net::HttpValidators& stored) const {
    // Shutting down: no further request of a lookup that is under way.
    if (stopping_) throw std::runtime_error("shutting down");
    Fetched fetched = fetch_(url, stored, [this] { return stopping_.load(); });
    const bool answered = common::IsSuccessStatus(fetched.status) || Gone(fetched.status) ||
                          (fetched.status == common::kHttpNotModified && !stored.empty());
    if (!answered) throw std::runtime_error("HTTP " + std::to_string(fetched.status));
    return fetched;
}

StoredAnswer HuggingFaceCatalog::Resolve(const std::string& name, const StoredAnswer* previous) const {
    StoredAnswer next;
    next.name = name;
    next.fetched_at = now_();

    // The repository found before: checked, not searched for again.
    if (previous != nullptr && !previous->repo.empty() && IsRepoId(previous->repo)) {
        net::HttpValidators stored;
        stored.etag = previous->etag;
        Fetched info = Get(ModelInfoUrl(previous->repo), stored);
        if (info.status == common::kHttpNotModified && !stored.empty()) {
            next = *previous;
            next.fetched_at = now_();
            if (!info.validators.etag.empty()) next.etag = info.validators.etag;
            return next;
        }
        if (common::IsSuccessStatus(info.status)) {
            const TemplateFacts facts =
                AnalyzeChatTemplate(ChatTemplateOf(ParseBody(info.body)).value_or(""));
            next.repo = previous->repo;
            next.etag = info.validators.etag;
            next.thinking_toggle = facts.thinking_toggle;
            next.efforts = facts.efforts;
            return next;
        }
        // Gone or closed: searched for again below.
    }

    // Every repository by that name, most downloaded first. Usually the
    // upstream is among them; when the copies and fine-tunes sharing its
    // name crowd it out, a second search reads only repositories that
    // declare no base model.
    std::vector<json> pages;
    std::optional<std::string> repo;
    for (const bool base_only : {false, true}) {
        Fetched page = Get(SearchUrl(name, base_only), {});
        // A search the API refuses says nothing about the model: trouble.
        if (!common::IsSuccessStatus(page.status)) {
            throw std::runtime_error("search: HTTP " + std::to_string(page.status));
        }
        pages.push_back(ParseBody(page.body));
        repo = PickUpstream(name, pages);
        if (repo) break;
    }
    if (!repo) {
        common::DefaultLogger().info("{}: no Hugging Face repository is named '{}'", kPluginName,
                                     name);
        return next;
    }
    Fetched info = Get(ModelInfoUrl(*repo), {});
    if (!common::IsSuccessStatus(info.status)) {
        // Closed to anonymous requests, or gone since the search: no answer,
        // searched for again once this one is stale.
        common::DefaultLogger().info("{}: '{}' is {}, whose model info answered HTTP {}",
                                     kPluginName, name, *repo, info.status);
        return next;
    }
    const std::optional<std::string> chat_template = ChatTemplateOf(ParseBody(info.body));
    const TemplateFacts facts = AnalyzeChatTemplate(chat_template.value_or(""));
    next.repo = *repo;
    next.etag = info.validators.etag;
    next.thinking_toggle = facts.thinking_toggle;
    next.efforts = facts.efforts;
    if (chat_template) {
        common::DefaultLogger().info("{}: {}", kPluginName, Describe(next, facts));
    } else {
        common::DefaultLogger().info("{}: '{}' is {}, which has no chat template", kPluginName,
                                     name, *repo);
    }
    return next;
}

void HuggingFaceCatalog::LoadStoredLocked() const {
    if (store_file_.empty()) return;
    try {
        const auto raw = common::ReadFile(store_file_, kMaxStoreBytes);
        if (raw.status == common::ReadFileResult::Status::kNotFound) return;
        if (!raw.ok()) throw std::runtime_error(raw.error);
        if (!llm::JsonDepthWithinLimit(raw.contents)) throw std::runtime_error("nested too deeply");
        const json stored = json::parse(raw.contents);
        if (!stored.is_object() || stored.value("version", 0) != kStoreVersion) {
            throw std::runtime_error("an unknown format version");
        }
        const auto entries = stored.find("answers");
        if (entries == stored.end() || !entries->is_object()) throw std::runtime_error("no answers");
        const std::int64_t now = now_();
        std::map<std::string, StoredAnswer> loaded;
        for (const auto& [key, entry] : entries->items()) {
            // A damaged entry is looked up again, never answered from; the
            // others stand.
            try {
                StoredAnswer answer = StoredAnswerOf(entry, now);
                if (!UpstreamName(answer.name) || Lowercase(answer.name) != key) continue;
                loaded.emplace(key, std::move(answer));
            } catch (const std::exception&) {
            }
        }
        answers_ = std::move(loaded);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("{}: the stored answers are unreadable ({}); looking models up again",
                                     kPluginName, error.what());
    }
}

void HuggingFaceCatalog::StoreLocked() const {
    // The oldest go first past the bound.
    while (answers_.size() > kMaxStoredAnswers) {
        const auto oldest = std::min_element(answers_.begin(), answers_.end(), [](const auto& a, const auto& b) {
            return a.second.fetched_at < b.second.fetched_at;
        });
        answers_.erase(oldest);
    }
    if (store_file_.empty()) return;
    // Serialized by fetch_mutex_ (the caller holds it): a failure costs only
    // the next server run its answers.
    try {
        json entries = json::object();
        for (const auto& [key, answer] : answers_) {
            entries[key] = json{{"name", answer.name},
                                {"repo", answer.repo},
                                {"etag", answer.etag},
                                {"fetched_at", answer.fetched_at},
                                {"thinking_toggle", answer.thinking_toggle},
                                {"efforts", answer.efforts}};
        }
        const json record{{"version", kStoreVersion}, {"answers", std::move(entries)}};
        const auto written = common::write_file(
            store_file_, record.dump(-1, ' ', false, json::error_handler_t::replace));
        if (!written.ok) throw std::runtime_error(written.error);
    } catch (const std::exception& failure) {
        common::DefaultLogger().warn("{}: storing the answers failed: {}", kPluginName,
                                     failure.what());
    }
}

}  // namespace minimal::metadata_huggingface
