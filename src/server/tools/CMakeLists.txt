minimal_server_module(tools
    DEPS llm session policy config hooks
    SOURCES
        permission_advisor.cpp
        arguments.cpp
        path_confinement.cpp
        file_access.cpp
        tool_registry.cpp
        tool_references.cpp
        aliased_tool.cpp
        tool_executor.cpp
        permission_model.cpp
        permission_spec.cpp
        tool_pool.cpp
        tool_output_spill.cpp
)
