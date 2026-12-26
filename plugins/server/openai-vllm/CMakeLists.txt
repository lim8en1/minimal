# The vllm dialect of provider-openai (minimal/ext/provider-openai/).
minimal_add_plugin(openai-vllm
    plugin.cpp
    vllm_dialect.cpp
    USES provider-openai)
