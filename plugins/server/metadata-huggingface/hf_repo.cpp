#include "hf_repo.hpp"

#include <algorithm>
#include <cstdint>
#include <regex>
#include <stdexcept>

#include "policy.hpp"

namespace minimal::metadata_huggingface {

using nlohmann::json;

namespace {

constexpr std::string_view kApiBase = "https://huggingface.co/api/models";

// ASCII only, whatever the locale: repository names are.
bool AsciiAlnum(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}
char AsciiLower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool NameChar(char c) { return AsciiAlnum(c) || c == '-' || c == '_' || c == '.'; }

bool IsName(std::string_view name) {
    return !name.empty() && name.size() <= kMaxNameBytes &&
           std::all_of(name.begin(), name.end(), NameChar) && name.front() != '.' &&
           name.front() != '-';
}

bool EqualsNoCase(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return AsciiLower(x) == AsciiLower(y);
           });
}

// One quantization or packaging label at the end of a GGUF name, after a
// separator: llama.cpp's quant types (Q4_K_M, IQ4_XS, TQ1_0, Q8_0, ...),
// float formats, the uploaders' markers (unsloth's UD, mradermacher's i1,
// an imatrix tag) and the -GGUF of a repository name.
const std::regex& QuantSuffix() {
    static const std::regex suffix(
        R"(^(.+?)[-._](gguf|i?q[0-9]+(_[a-z0-9]+)*|tq[0-9]+_[0-9]+|bf16|fp16|fp32|f16|f32|fp8|mxfp4(_moe)?|nvfp4|ud|i1|imat|imatrix)$)",
        std::regex::icase | std::regex::ECMAScript);
    return suffix;
}

// Unknown or nonsensical (negative): none.
std::int64_t Downloads(const json& result) {
    const auto it = result.find("downloads");
    if (it == result.end() || !it->is_number_integer()) return 0;
    return std::max<std::int64_t>(it->get<std::int64_t>(), 0);
}

// A quantization or adapter of another repository: what it renders with is
// the other's, and its own config rarely carries it.
bool Derived(const json& result) {
    const auto tags = result.find("tags");
    if (tags == result.end() || !tags->is_array()) return false;
    return std::any_of(tags->begin(), tags->end(), [](const json& tag) {
        if (!tag.is_string()) return false;
        const std::string& text = tag.get_ref<const std::string&>();
        return text.rfind("base_model:quantized:", 0) == 0 || text.rfind("base_model:adapter:", 0) == 0;
    });
}

// "<relation>:<repo>" or "<repo>" after a tag's `base_model:`: a relation
// has no slash, a repository id has one.
struct BaseModelTag {
    std::string_view relation;  // empty: the bare base_model:<repo> tag
    std::string_view repo;
};
std::optional<BaseModelTag> BaseModelTagOf(std::string_view tag) {
    constexpr std::string_view kPrefix = "base_model:";
    if (tag.substr(0, kPrefix.size()) != kPrefix) return std::nullopt;
    tag.remove_prefix(kPrefix.size());
    const auto colon = tag.find(':');
    if (colon != std::string_view::npos && colon < tag.find('/')) {
        return BaseModelTag{tag.substr(0, colon), tag.substr(colon + 1)};
    }
    return BaseModelTag{{}, tag};
}

bool HasTag(const json& result, std::string_view wanted) {
    const auto tags = result.find("tags");
    if (tags == result.end() || !tags->is_array()) return false;
    return std::any_of(tags->begin(), tags->end(), [&](const json& tag) {
        return tag.is_string() && tag.get_ref<const std::string&>() == wanted;
    });
}

}  // namespace

std::optional<std::string> UpstreamName(std::string_view artifact) {
    // Bounded before anything else: the regex below recurses per character.
    if (artifact.size() > kMaxArtifactBytes) return std::nullopt;
    // A repository id's owner is the uploader's, not the model's.
    if (const auto slash = artifact.rfind('/'); slash != std::string_view::npos) {
        artifact.remove_prefix(slash + 1);
    }
    std::string name(artifact);
    constexpr std::string_view kGguf = ".gguf";
    if (name.size() > kGguf.size() &&
        EqualsNoCase(std::string_view(name).substr(name.size() - kGguf.size()), kGguf)) {
        name.resize(name.size() - kGguf.size());
    }
    // A split GGUF's shard, "-00001-of-00002": llama.cpp's gguf-split names.
    static const std::regex shard(R"(^(.+)-[0-9]{5}-of-[0-9]{5}$)", std::regex::ECMAScript);
    std::smatch match;
    if (std::regex_match(name, match, shard)) name = match[1].str();
    while (std::regex_match(name, match, QuantSuffix())) name = match[1].str();
    if (!IsName(name)) return std::nullopt;
    return name;
}

bool IsRepoId(std::string_view id) {
    const auto slash = id.find('/');
    if (slash == std::string_view::npos) return false;
    return IsName(id.substr(0, slash)) && IsName(id.substr(slash + 1));
}

std::optional<std::string> PickUpstream(std::string_view name, const std::vector<json>& pages) {
    std::optional<std::string> best;
    std::int64_t best_downloads = -1;
    for (const json& page : pages) {
        if (!page.is_array()) continue;
        for (const json& result : page) {
            if (!result.is_object()) continue;
            const auto id = result.find("id");
            if (id == result.end() || !id->is_string()) continue;
            const std::string& repo = id->get_ref<const std::string&>();
            if (!IsRepoId(repo) || !EqualsNoCase(repo.substr(repo.find('/') + 1), name)) continue;
            if (Derived(result)) continue;
            const std::int64_t downloads = Downloads(result);
            // Most downloaded; a tie goes to the smaller id, so the pick
            // does not depend on the order of the pages.
            if (downloads > best_downloads || (downloads == best_downloads && best && repo < *best)) {
                best = repo;
                best_downloads = downloads;
            }
        }
    }
    return best;
}

std::string SearchUrl(std::string_view name, bool base_only) {
    // Nothing that could need escaping or change the request is spliced in.
    if (!IsName(name)) throw std::invalid_argument("not a repository name");
    std::string url(kApiBase);
    url += "?search=";
    url += name;
    url += "&sort=downloads&direction=-1&limit=" + std::to_string(kSearchResults);
    if (base_only) url += "&base_model_relation=base";
    return url;
}

std::string ModelInfoUrl(std::string_view repo) {
    // expand[]=config: the repository's config summary, which carries its
    // chat template; brackets escaped.
    if (!IsRepoId(repo)) throw std::invalid_argument("not a repository id");
    std::string url(kApiBase);
    url += "/";
    url += repo;
    url += "?expand%5B%5D=config";
    return url;
}

bool QuantizationOf(const json& result, std::string_view upstream) {
    if (!result.is_object()) return false;
    bool declared = false;
    if (const auto tags = result.find("tags"); tags != result.end() && tags->is_array()) {
        for (const json& tag : *tags) {
            if (!tag.is_string()) continue;
            const auto base = BaseModelTagOf(tag.get_ref<const std::string&>());
            if (!base) continue;
            // Another base model (a merge) or relation (a fine-tune, an
            // adapter): not only a quantization of the upstream.
            if (!EqualsNoCase(base->repo, upstream)) return false;
            if (base->relation.empty()) continue;
            if (base->relation != "quantized") return false;
            declared = true;
        }
    }
    if (const auto card = result.find("cardData"); card != result.end() && card->is_object()) {
        const auto base = card->find("base_model");
        if (base != card->end()) {
            const auto names = [&] {
                if (base->is_string()) return std::vector<json>{*base};
                if (base->is_array()) return base->get<std::vector<json>>();
                return std::vector<json>{json()};
            }();
            if (names.empty()) return false;
            for (const json& name : names) {
                if (!name.is_string() || !EqualsNoCase(name.get_ref<const std::string&>(), upstream)) {
                    return false;
                }
            }
        }
        if (const auto relation = card->find("base_model_relation"); relation != card->end()) {
            if (!relation->is_string() || *relation != "quantized") return false;
            declared = declared || base != card->end();
        }
    }
    return declared;
}

std::optional<std::string> PickGgufCopy(std::string_view upstream, const std::vector<json>& pages) {
    if (!IsRepoId(upstream)) return std::nullopt;
    const std::string_view upstream_name = upstream.substr(upstream.find('/') + 1);
    std::optional<std::string> best;
    std::int64_t best_downloads = -1;
    for (const json& page : pages) {
        if (!page.is_array()) continue;
        for (const json& result : page) {
            if (!result.is_object()) continue;
            const auto id = result.find("id");
            if (id == result.end() || !id->is_string()) continue;
            const std::string& repo = id->get_ref<const std::string&>();
            if (!IsRepoId(repo) || EqualsNoCase(repo, upstream)) continue;
            if (!HasTag(result, "gguf") || !QuantizationOf(result, upstream)) continue;
            // Its own name, without the labels a GGUF name carries, is the
            // upstream's: a renamed variant is another model, whatever it
            // declares.
            const std::optional<std::string> name = UpstreamName(repo);
            if (!name || !EqualsNoCase(*name, upstream_name)) continue;
            const std::int64_t downloads = Downloads(result);
            if (downloads > best_downloads || (downloads == best_downloads && best && repo < *best)) {
                best = repo;
                best_downloads = downloads;
            }
        }
    }
    return best;
}

std::string GgufInfoUrl(std::string_view repo) {
    if (!IsRepoId(repo)) throw std::invalid_argument("not a repository id");
    std::string url(kApiBase);
    url += "/";
    url += repo;
    // expand[]=gguf: what Hugging Face read out of the model file's header,
    // its chat template among it; tags and cardData: its relation to its
    // base model, checked again on what is read. Brackets escaped.
    url += "?expand%5B%5D=gguf&expand%5B%5D=tags&expand%5B%5D=cardData";
    return url;
}

}  // namespace minimal::metadata_huggingface
