#pragma once

// From an artifact hint to the upstream repository on Hugging Face. Pure: no
// I/O.
//
// The hint (llm::MetadataQuery::artifact) names the weights a server runs: a
// GGUF file's base name ("Qwen3.5-4B-IQ4_XS") or a repository of them
// ("unsloth/Qwen3.5-4B-GGUF"). UpstreamName takes the repository part off
// a split file's shard suffix ("-00001-of-00002") and the quantization labels
// a GGUF name carries ("-IQ4_XS", "-UD-Q6_K_XL", ".Q4_K_M", "-GGUF", ...),
// leaving the model's own name ("Qwen3.5-4B").
//
// PickUpstream chooses among search results: only a repository whose name IS
// that name (case aside) -- never one that merely contains it -- and not a
// quantization or adapter of another (their tags say `base_model:quantized:`
// / `base_model:adapter:`), the most downloaded of those. None: no answer;
// a near name is never taken for the model.
//
// PickGgufCopy chooses the repository whose template stands in for an
// upstream that has none (a Mistral-format one, whose template lives only in
// its GGUF files): a GGUF repository that declares itself a quantization of
// that upstream and of nothing else -- not a fine-tune, adapter, merge or a
// quantization of another -- and whose name, without its quantization labels,
// is the upstream's ("unsloth/NemoChonk-Nano-95B-A7B-Preview-GGUF"), so a
// renamed variant ("...-Uncensored-GGUF") that calls itself a quantization
// is not taken either. The most downloaded of those.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace minimal::metadata_huggingface {

// The model name to look up for `artifact`, or nullopt when nothing
// searchable is left (empty, too long, or characters no repository name
// has).
std::optional<std::string> UpstreamName(std::string_view artifact);

// "<owner>/<name>", each part what Hugging Face allows in a repository id.
bool IsRepoId(std::string_view id);

// The chosen repository id among `pages` (search responses: arrays of
// {"id", "downloads", "tags"}), or nullopt.
std::optional<std::string> PickUpstream(std::string_view name, const std::vector<nlohmann::json>& pages);

// The API URLs: a search for `name`, most downloaded first (`base_only`:
// only repositories declaring no base model), and one repository's model
// info with its config (where the chat template is). `name` must be one
// UpstreamName gives and `repo` pass IsRepoId -- nothing in them then needs
// escaping; anything else throws std::invalid_argument.
std::string SearchUrl(std::string_view name, bool base_only);
std::string ModelInfoUrl(std::string_view repo);

// Whether `result` (a search result or a model info) declares itself a
// quantization of `upstream` and of nothing else: a `base_model:quantized:
// <upstream>` tag, or cardData naming `upstream` as its only base model with
// `base_model_relation: quantized`; and no tag or cardData naming another
// base model or relation.
bool QuantizationOf(const nlohmann::json& result, std::string_view upstream);

// The GGUF copy of `upstream` (a repository id; anything else has none)
// among `pages` (search responses), or nullopt.
std::optional<std::string> PickGgufCopy(std::string_view upstream, const std::vector<nlohmann::json>& pages);

// A GGUF repository's model info with the metadata Hugging Face extracted
// from its model file (its chat template) and its relation to its base
// model: the API only, never a model file. `repo` must pass IsRepoId.
std::string GgufInfoUrl(std::string_view repo);

}  // namespace minimal::metadata_huggingface
