# include/minimal/ext/provider-openai/: the dialect contract a platform plugin
# implements (minimal_add_plugin(... USES provider-openai)).
minimal_add_plugin(provider-openai
    plugin.cpp
    openai_dialects.cpp
    openai_request.cpp
    openai_response.cpp
    openai_stream_reassembler.cpp
    openai_error_mapping.cpp
    openai_model_catalog.cpp
    openai_variant_params.cpp
    openai_options.cpp
    openai_provider.cpp
    openai_token_counter.cpp)
