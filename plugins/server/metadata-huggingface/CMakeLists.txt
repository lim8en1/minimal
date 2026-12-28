# The Hugging Face metadata catalog: effort ladders and thinking toggles of
# self-hosted models, read from their upstream repository's chat template.
minimal_add_plugin(metadata-huggingface
    plugin.cpp
    hf_settings.cpp
    hf_repo.cpp
    hf_template.cpp
    hf_catalog.cpp)
