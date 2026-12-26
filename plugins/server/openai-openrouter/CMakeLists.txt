# The openrouter dialect of provider-openai (minimal/ext/provider-openai/).
minimal_add_plugin(openai-openrouter
    plugin.cpp
    openrouter_dialect.cpp
    USES provider-openai)
