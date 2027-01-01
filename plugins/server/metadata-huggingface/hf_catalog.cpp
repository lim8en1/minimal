#include "hf_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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

// Bumped when the stored shape changes, or the template reading does (an
// unchanged repository's check keeps what was read before): an older file is
// then discarded, not misread. 2: template_repo; named literals, aliases.
constexpr int kStoreVersion = 2;  // NOLINT(readability-magic-numbers) -- an identifier, not a limit

// Drops the oldest answers past kMaxStoredAnswers, in one pass: a stored
// file may hold far more than the bound, and removing one oldest at a time
// rescanned the whole map for each.
void PruneOldest(std::map<std::string, StoredAnswer>& answers) {
    if (answers.size() <= kMaxStoredAnswers) return;
    std::vector<std::map<std::string, StoredAnswer>::iterator> order;
    order.reserve(answers.size());
    for (auto it = answers.begin(); it != answers.end(); ++it) order.push_back(it);
    const auto excess = static_cast<std::ptrdiff_t>(answers.size() - kMaxStoredAnswers);
    std::nth_element(order.begin(), order.begin() + excess, order.end(),
                     [](const auto& a, const auto& b) {
                         return a->second.fetched_at < b->second.fetched_at;
                     });
    for (auto it = order.begin(); it != order.begin() + excess; ++it) answers.erase(*it);
}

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

// `shape`: a search page is a list, a model's info an object. Anything else
// is trouble, as unparseable JSON is -- read as an empty answer, it would
// pass for "no repository of that name", a final miss.
json ParseBody(const std::string& body, json::value_t shape) {
    if (!llm::JsonDepthWithinLimit(body)) throw std::runtime_error("a response nested too deeply");
    json parsed;
    try {
        parsed = json::parse(body);
    } catch (const json::exception&) {
        throw std::runtime_error("a response that is not JSON");
    }
    if (parsed.type() != shape) throw std::runtime_error("a response of the wrong shape");
    return parsed;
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
    answer.template_repo = entry.value("template_repo", std::string());
    if (!answer.template_repo.empty() && !IsRepoId(answer.template_repo)) {
        throw std::runtime_error("a bad template repository");
    }
    answer.template_etag = CleanValidator(entry, "template_etag");
    answer.fetched_at = entry.value("fetched_at", std::int64_t{0});
    // A time in the future (a clock set back) would keep it fresh until the
    // clock caught up: it reads as ancient instead.
    // A negative one, likewise -- and an age taken from it would overflow.
    if (answer.fetched_at > now || answer.fetched_at < 0) answer.fetched_at = 0;
    // Facts belong to a repository's template: none without one.
    if (answer.repo.empty() || answer.template_repo.empty()) {
        answer.template_repo.clear();
        answer.template_etag.clear();
        return answer;
    }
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
    const std::string lent =
        answer.template_repo == answer.repo ? "" : " (its template from " + answer.template_repo + ")";
    return "'" + answer.name + "' is " + answer.repo + lent + ": " + text;
}

void Apply(StoredAnswer& answer, const TemplateFacts& facts) {
    answer.thinking_toggle = facts.thinking_toggle;
    answer.efforts = facts.efforts;
}

// The stored answers parsed entry by entry, as a json::parse callback: each
// entry under the answers object is read back once complete and then
// dropped, the rest of the document kept (an entry that is no object is no
// answer, and stays). An entry or answers member named twice is the second,
// as in a DOM.
class StoredAnswersReader {
public:
    explicit StoredAnswersReader(std::int64_t now) : now_(now) {}

    bool operator()(int depth, json::parse_event_t event, json& parsed) {
        switch (event) {
            case json::parse_event_t::object_start:
            case json::parse_event_t::array_start:
                if (depth == 0) root_object_ = event == json::parse_event_t::object_start;
                if (depth == 1) {
                    in_answers_ = root_object_ && key_ == "answers" &&
                                  event == json::parse_event_t::object_start;
                }
                return true;
            case json::parse_event_t::key:
                if (depth == 1) {
                    key_ = parsed.get<std::string>();
                    in_answers_ = false;
                    if (key_ == "answers") answers_.clear();
                } else if (depth == 2 && in_answers_) {
                    name_ = parsed.get<std::string>();
                    answers_.erase(name_);
                }
                return true;
            case json::parse_event_t::object_end:
                if (depth != 2 || !in_answers_) return true;
                Keep(parsed);
                return false;
            default: return true;
        }
    }

    std::map<std::string, StoredAnswer> Take() { return std::move(answers_); }

private:
    void Keep(const json& entry) {
        // A damaged entry is looked up again, never answered from; the
        // others stand.
        try {
            StoredAnswer answer = StoredAnswerOf(entry, now_);
            if (!UpstreamName(answer.name) || Lowercase(answer.name) != name_) return;
            answers_.emplace(name_, std::move(answer));
        } catch (const std::exception&) {
        }
    }

    const std::int64_t now_;
    bool root_object_ = false;
    bool in_answers_ = false;  // inside the root's answers object
    std::string key_;          // the root member being parsed
    std::string name_;         // the entry being parsed
    std::map<std::string, StoredAnswer> answers_;
};

// A GGUF copy's model info's template, when the info still declares it a
// quantization of `upstream` (what was chosen from a search result is
// checked again on the repository's own word).
std::optional<std::string> CopyTemplateOf(const json& info, const std::string& upstream) {
    if (!QuantizationOf(info, upstream)) return std::nullopt;
    return GgufChatTemplateOf(info);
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
                                       Fetcher fetch, Clock now,
                                       lifetime::PendingTaskService* tasks)
    : settings_(settings),
      store_file_(std::move(store_file)),
      fetch_(std::move(fetch)),
      now_(std::move(now)),
      tasks_(tasks) {}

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
    // A pending task while it asks: its thread may be one the server's exit
    // joins before the plugins shut down (a discovery refresh filling its
    // listing), and the exit's cancel then abandons the request -- Shutdown's
    // stopping_ would come only after that join waited out fetch_timeout.
    std::unique_ptr<lifetime::PendingTask> task;
    if (tasks_ != nullptr) {
        task = tasks_->Begin(std::string(kPluginName) + ": model lookup",
                             lifetime::PendingTaskKind::kModelMetadata);
    }
    std::optional<StoredAnswer> previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = answers_.find(key); it != answers_.end()) previous = it->second;
    }
    StoredAnswer fresh;
    std::string error;
    task_ = task.get();
    try {
        fresh = Resolve(*name, previous ? &*previous : nullptr);
    } catch (const std::exception& failure) {
        error = failure.what();
    } catch (...) {
        // A fetcher's own throw is a failure like any other, and task_ must
        // not outlive the handle it names.
        error = "unknown failure";
    }
    const bool abandoned = AbandonedLocked();
    task_ = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    // Abandoned by shutdown or the cancel: nothing is stored or published,
    // and no back-off -- this was no failure of Hugging Face's.
    if (abandoned) return {previous ? AnswerOf(*previous) : std::nullopt, !previous};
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

bool HuggingFaceCatalog::AbandonedLocked() const {
    return stopping_.load() || (task_ != nullptr && task_->cancel_requested());
}

Fetched HuggingFaceCatalog::Get(const std::string& url, const net::HttpValidators& stored) const {
    // Abandoned: no further request of a lookup that is under way.
    if (AbandonedLocked()) throw std::runtime_error("shutting down");
    Fetched fetched = fetch_(url, stored, [this] { return AbandonedLocked(); });
    const bool answered = common::IsSuccessStatus(fetched.status) || Gone(fetched.status) ||
                          (fetched.status == common::kHttpNotModified && !stored.empty());
    if (!answered) throw std::runtime_error("HTTP " + std::to_string(fetched.status));
    return fetched;
}

StoredAnswer HuggingFaceCatalog::Resolve(const std::string& name, const StoredAnswer* previous) const {
    StoredAnswer next;
    next.name = name;
    next.fetched_at = now_();
    std::vector<json> pages;  // the search's, once one is made

    // The repository found before: checked, not searched for again.
    if (previous != nullptr && !previous->repo.empty() && IsRepoId(previous->repo)) {
        net::HttpValidators stored;
        stored.etag = previous->etag;
        Fetched info = Get(ModelInfoUrl(previous->repo), stored);
        if (info.status == common::kHttpNotModified && !stored.empty()) {
            next.repo = previous->repo;
            next.etag = info.validators.etag.empty() ? previous->etag : info.validators.etag;
            // Its own template, unchanged: so is what it says.
            if (previous->template_repo == previous->repo) {
                next.template_repo = previous->template_repo;
                next.thinking_toggle = previous->thinking_toggle;
                next.efforts = previous->efforts;
                return next;
            }
            // Still none of its own: the copy that lent one is checked, or
            // one is chosen (there may be one now).
            if (auto kept = CheckCopy(*previous, next)) return *kept;
            return FromCopy(std::move(next), pages, false);
        }
        if (common::IsSuccessStatus(info.status)) {
            next.repo = previous->repo;
            next.etag = info.validators.etag;
            const json body = ParseBody(info.body, json::value_t::object);
            // Changed, and still without a template: the copy that lent one
            // is checked on its own ETag before another is chosen.
            if (!ChatTemplateOf(body) && previous->template_repo != previous->repo) {
                if (auto kept = CheckCopy(*previous, next)) return *kept;
            }
            return FromUpstream(std::move(next), body, pages, false);
        }
        // Gone or closed: searched for again below.
    }

    // Every repository by that name, most downloaded first. Usually the
    // upstream is among them; when the copies and fine-tunes sharing its
    // name crowd it out, a second search reads only repositories that
    // declare no base model.
    std::optional<std::string> repo;
    for (const bool base_only : {false, true}) {
        Fetched page = Get(SearchUrl(name, base_only), {});
        // A search the API refuses says nothing about the model: trouble.
        if (!common::IsSuccessStatus(page.status)) {
            throw std::runtime_error("search: HTTP " + std::to_string(page.status));
        }
        pages.push_back(ParseBody(page.body, json::value_t::array));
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
    next.repo = *repo;
    next.etag = info.validators.etag;
    const json body = ParseBody(info.body, json::value_t::object);
    return FromUpstream(std::move(next), body, pages, true);
}

StoredAnswer HuggingFaceCatalog::FromUpstream(StoredAnswer next, const json& info,
                                              std::vector<json>& pages, bool log) const {
    const std::optional<std::string> chat_template = ChatTemplateOf(info);
    if (!chat_template) return FromCopy(std::move(next), pages, log);
    const TemplateFacts facts = AnalyzeChatTemplate(*chat_template);
    next.template_repo = next.repo;
    Apply(next, facts);
    if (log) common::DefaultLogger().info("{}: {}", kPluginName, Describe(next, facts));
    return next;
}

StoredAnswer HuggingFaceCatalog::FromCopy(StoredAnswer next, std::vector<json>& pages, bool log) const {
    // The copies are among the search's results for the name; a check of a
    // stored answer has made no search yet.
    if (pages.empty()) {
        Fetched page = Get(SearchUrl(next.name, false), {});
        if (!common::IsSuccessStatus(page.status)) {
            throw std::runtime_error("search: HTTP " + std::to_string(page.status));
        }
        pages.push_back(ParseBody(page.body, json::value_t::array));
    }
    const std::optional<std::string> copy = PickGgufCopy(next.repo, pages);
    if (copy) {
        Fetched info = Get(GgufInfoUrl(*copy), {});
        // A copy gone since the search lends nothing: none, chosen again
        // once this answer is stale.
        if (common::IsSuccessStatus(info.status)) {
            const json copy_info = ParseBody(info.body, json::value_t::object);
            if (const auto chat_template = CopyTemplateOf(copy_info, next.repo)) {
                const TemplateFacts facts = AnalyzeChatTemplate(*chat_template);
                next.template_repo = *copy;
                next.template_etag = info.validators.etag;
                Apply(next, facts);
                if (log) common::DefaultLogger().info("{}: {}", kPluginName, Describe(next, facts));
                return next;
            }
        }
    }
    if (log) {
        common::DefaultLogger().info("{}: '{}' is {}, which has no chat template{}", kPluginName,
                                     next.name, next.repo,
                                     copy ? ", nor has its GGUF copy " + *copy : ", nor a GGUF copy of that name");
    }
    return next;
}

std::optional<StoredAnswer> HuggingFaceCatalog::CheckCopy(const StoredAnswer& previous,
                                                          StoredAnswer next) const {
    if (previous.template_repo.empty() || !IsRepoId(previous.template_repo)) return std::nullopt;
    net::HttpValidators stored;
    stored.etag = previous.template_etag;
    Fetched info = Get(GgufInfoUrl(previous.template_repo), stored);
    next.template_repo = previous.template_repo;
    if (info.status == common::kHttpNotModified && !stored.empty()) {
        next.template_etag = info.validators.etag.empty() ? previous.template_etag : info.validators.etag;
        next.thinking_toggle = previous.thinking_toggle;
        next.efforts = previous.efforts;
        return next;
    }
    if (!common::IsSuccessStatus(info.status)) return std::nullopt;
    const auto chat_template =
        CopyTemplateOf(ParseBody(info.body, json::value_t::object), next.repo);
    if (!chat_template) return std::nullopt;
    next.template_etag = info.validators.etag;
    Apply(next, AnalyzeChatTemplate(*chat_template));
    return next;
}

void HuggingFaceCatalog::LoadStoredLocked() const {
    if (store_file_.empty()) return;
    try {
        const auto raw = common::ReadFile(store_file_, kMaxStoreBytes);
        if (raw.status == common::ReadFileResult::Status::kNotFound) return;
        if (!raw.ok()) throw std::runtime_error(raw.error);
        if (!llm::JsonDepthWithinLimit(raw.contents)) throw std::runtime_error("nested too deeply");
        // Each entry read back as it is parsed: the file's DOM is several
        // times its text.
        StoredAnswersReader reader(now_());
        const json stored = json::parse(raw.contents, std::ref(reader));
        const auto version = stored.is_object() ? stored.find("version") : stored.end();
        // An older version's answers were read the old way: looked up again,
        // quietly -- an upgrade is no damage.
        if (version != stored.end() && version->is_number_integer() &&
            version->get<std::int64_t>() >= 1 && version->get<std::int64_t>() < kStoreVersion) {
            common::DefaultLogger().info("{}: the stored answers are from an older version; looking models up again",
                                         kPluginName);
            return;
        }
        if (version == stored.end() || !version->is_number_integer() ||
            version->get<std::int64_t>() != kStoreVersion) {
            throw std::runtime_error("an unknown format version");
        }
        const auto entries = stored.find("answers");
        if (entries == stored.end() || !entries->is_object()) throw std::runtime_error("no answers");
        std::map<std::string, StoredAnswer> loaded = reader.Take();
        PruneOldest(loaded);
        answers_ = std::move(loaded);
    } catch (const std::exception& error) {
        common::DefaultLogger().warn("{}: the stored answers are unreadable ({}); looking models up again",
                                     kPluginName, error.what());
    }
}

void HuggingFaceCatalog::StoreLocked() const {
    // The oldest go first past the bound.
    PruneOldest(answers_);
    if (store_file_.empty()) return;
    // Serialized by fetch_mutex_ (the caller holds it): a failure costs only
    // the next server run its answers.
    try {
        json entries = json::object();
        for (const auto& [key, answer] : answers_) {
            entries[key] = json{{"name", answer.name},
                                {"repo", answer.repo},
                                {"etag", answer.etag},
                                {"template_repo", answer.template_repo},
                                {"template_etag", answer.template_etag},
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
