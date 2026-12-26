# The litellm dialect of provider-openai (minimal/ext/provider-openai/).
minimal_add_plugin(openai-litellm
    plugin.cpp
    litellm_dialect.cpp
    USES provider-openai)
