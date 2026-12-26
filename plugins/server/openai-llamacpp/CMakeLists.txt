# The llamacpp dialect of provider-openai (minimal/ext/provider-openai/).
minimal_add_plugin(openai-llamacpp
    plugin.cpp
    llamacpp_dialect.cpp
    USES provider-openai)
