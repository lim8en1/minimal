# The deepseek dialect of provider-openai (minimal/ext/provider-openai/).
minimal_add_plugin(openai-deepseek
    plugin.cpp
    deepseek_dialect.cpp
    USES provider-openai)
