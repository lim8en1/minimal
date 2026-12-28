minimal_server_module(config
    DEPS llm policy store
    SOURCES
        frontmatter.cpp
        permission_codec.cpp
        discovery_cache.cpp
        model_catalog_service.cpp
        providers_config.cpp
        provider_config_extensions.cpp
        secrets.cpp
        settings_config.cpp
        retention.cpp
        hooks_config.cpp
        config_bundle.cpp
        project_dirs.cpp
        project_trust.cpp
)
