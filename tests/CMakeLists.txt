# The test SDK (tests/sdk/include/minimal/testing/, listed in
# scripts/test_sdk_headers.txt): the fakes and helpers a plugin's own tests
# may use, header-only and framework-free. One target per plugin kind, each
# with the core that kind builds against; minimal_add_user_plugin_test
# (cmake/MinimalPlugins.cmake) links the one its kind needs. The client core
# carries FTXUI's headers, and its code, whole (src/client/CMakeLists.txt).
# Neither is installed nor exported, as the SDK is not.
add_library(minimal_plugin_test_support INTERFACE)
add_library(minimal::plugin_test_support ALIAS minimal_plugin_test_support)
target_include_directories(minimal_plugin_test_support INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/sdk/include")
target_link_libraries(minimal_plugin_test_support INTERFACE minimal::server_core)
add_library(minimal_client_plugin_test_support INTERFACE)
add_library(minimal::client_plugin_test_support ALIAS minimal_client_plugin_test_support)
target_include_directories(minimal_client_plugin_test_support INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/sdk/include")
target_link_libraries(minimal_client_plugin_test_support INTERFACE minimal::client_core)

# tests/support is a target the in-tree tests link (fakes shared across suites,
# server and plugin tests alike, over the test SDK). It is neither installed
# nor exported.
add_library(minimal_test_support INTERFACE)
add_library(minimal::test_support ALIAS minimal_test_support)
target_include_directories(minimal_test_support INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/support")
target_link_libraries(minimal_test_support INTERFACE minimal::plugin_test_support)

# Test binaries are EXCLUDE_FROM_ALL: a plain build (`make build`) skips them.
# `minimal_test_binaries` (below) builds them; `make test` does so before ctest.
add_executable(minimal_tests EXCLUDE_FROM_ALL
    permission_test.cpp
    config_migration_test.cpp
    permission_spec_test.cpp
    permissions_brief_test.cpp
    permission_advisor_test.cpp
    pattern_match_test.cpp
    path_confinement_test.cpp
    json_depth_test.cpp
    proto_fwd_test.cpp
    sse_parser_test.cpp
    frontmatter_test.cpp
    name_table_test.cpp
    name_resolution_test.cpp
    compaction_boundary_test.cpp
    transcript_repair_test.cpp
    compaction_strategy_test.cpp
    compaction_trigger_test.cpp
    context_compactor_test.cpp
    structured_compaction_test.cpp
    json_schema_test.cpp
    template_test.cpp
    node_plugin_test.cpp
    bundled_assets_test.cpp
    bundled_presets_acceptance_test.cpp
    examples_parse_test.cpp
    chat_request_bench.cpp
    permission_bench.cpp
    client_args_test.cpp
    client_plugins_test.cpp
    commands_test.cpp
    replaceable_commands_test.cpp
    secret_import_test.cpp
    command_catalog_test.cpp
    command_router_test.cpp
    dotenv_test.cpp
    commands_md_test.cpp
    command_body_migration_test.cpp
    command_source_migration_test.cpp
    token_accounting_test.cpp
    context_meter_test.cpp
    tokens_estimate_test.cpp
    cancel_token_test.cpp
    sidecar_test.cpp
    tool_output_spill_test.cpp
    config_paths_test.cpp
    file_lock_test.cpp
    logger_test.cpp
    periodic_task_test.cpp
    sqlite_util_test.cpp
    tool_executor_test.cpp
    read_roots_test.cpp
    permission_model_test.cpp
    agent_loop_test.cpp
    agent_loop_fallback_test.cpp
    repetition_guard_test.cpp
    http_client_test.cpp
    body_pipe_test.cpp
    openai_request_test.cpp
    openai_response_test.cpp
    openai_stream_test.cpp
    openai_error_mapping_test.cpp
    openai_provider_test.cpp
    openai_options_test.cpp
    openai_reasoning_test.cpp
    openai_reasoning_live_test.cpp
    openai_token_count_live_test.cpp
    plugin_loader_test.cpp
    config_check_test.cpp
    plugin_discovery_test.cpp
    aliased_tool_test.cpp
    provider_factory_registry_test.cpp
    model_catalog_test.cpp
    config_schema_test.cpp
    plugin_config_store_test.cpp
    model_catalog_live_test.cpp
    permission_codec_test.cpp
    providers_config_test.cpp
    secrets_test.cpp
    subagents_plugin_test.cpp
    skills_plugin_test.cpp
    mcps_config_test.cpp
    channels_config_test.cpp
    signals_message_test.cpp
    scheduler_test.cpp
    mcp_naming_test.cpp
    mcp_tool_test.cpp
    mcp_connection_test.cpp
    mcp_client_manager_test.cpp
    mcp_signal_channel_test.cpp
    signal_router_test.cpp
    session_mcp_test.cpp
    mcp_e2e_test.cpp
    sanity_check_test.cpp
    startup_deadline_test.cpp
    headless_jsonl_test.cpp
    own_turn_scope_test.cpp
    plugin_command_test.cpp
    fd_hygiene_test.cpp
    settings_config_test.cpp
    config_reader_test.cpp
    config_docs_drift_test.cpp
    last_selection_test.cpp
    clipboard_test.cpp
    read_file_test.cpp
    agent_preset_frontmatter_test.cpp
    agent_preset_registry_test.cpp
    provider_instance_cache_test.cpp
    file_access_test.cpp
    atomic_write_test.cpp
    tools_fs_test.cpp
    tools_search_test.cpp
    tools_bash_test.cpp
    tool_pool_test.cpp
    tool_registry_test.cpp
    tool_references_test.cpp
    reload_registry_test.cpp
    skill_registry_test.cpp
    project_dirs_test.cpp
    project_context_test.cpp
    skill_tool_test.cpp
    proto_convert_test.cpp
    pending_requests_test.cpp
    event_queue_test.cpp
    event_broadcaster_test.cpp
    event_translator_test.cpp
    command_executor_test.cpp
    wire_permission_checker_test.cpp
    wire_confirmation_broker_test.cpp
    wire_plugin_prompt_broker_test.cpp
    session_wiring_test.cpp
    session_observer_test.cpp
    context_contributor_test.cpp
    session_store_test.cpp
    session_retention_store_test.cpp
    session_thinking_migration_test.cpp
    session_naming_test.cpp
    session_test.cpp
    tool_source_activation_test.cpp
    pause_gate_test.cpp
    wake_policy_test.cpp
    project_trust_test.cpp
    attributed_registry_test.cpp
    serial_executor_test.cpp
    server_housekeeping_test.cpp
    pending_tasks_test.cpp
    rewind_test.cpp
    session_registry_test.cpp
    session_status_hub_test.cpp
    session_support_test.cpp
    subagent_test.cpp
    tool_history_test.cpp
    session_service_test.cpp
    subagent_e2e_test.cpp
    headless_e2e_test.cpp
    server_spawn_test.cpp
    rpc_server_socket_test.cpp
    server_check_test.cpp
    plugin_storage_test.cpp
    plugin_rpc_test.cpp
    checklist_test.cpp
    tool_shape_conformance_test.cpp
    memory_test.cpp
    memory_scopes_test.cpp
    checklist_view_test.cpp
    tasks_view_test.cpp
    color_downsample_test.cpp
    theme_test.cpp
    ui_config_test.cpp
    config_file_io_test.cpp
    streaming_markdown_view_test.cpp
    markdown_render_golden_test.cpp
    inline_flow_test.cpp
    syntax_highlighter_test.cpp
    common_utf8_test.cpp
    common_clock_test.cpp
    common_units_test.cpp
    common_notice_tags_test.cpp
    common_signal_frame_test.cpp
    session_state_test.cpp
    session_state_invariants_test.cpp
    app_state_test.cpp
    unit_index_test.cpp
    observer_events_test.cpp
    view_factory_test.cpp
    chat_view_scroll_test.cpp
    tab_bar_test.cpp
    notice_line_test.cpp
    status_bar_test.cpp
    frame_renderer_test.cpp
    utf8_test.cpp
    prompt_wrap_test.cpp
    prompt_editor_test.cpp
    modal_host_test.cpp
    modal_stack_test.cpp
    ask_view_test.cpp
    per_tab_prompt_editor_test.cpp
    keybindings_test.cpp
    keybinding_dispatch_test.cpp
    key_event_parser_test.cpp
    rpc_queue_test.cpp
    startup_warnings_test.cpp
    picker_model_test.cpp
    subagent_picker_model_test.cpp
    keymap_help_model_test.cpp
    model_picker_model_test.cpp
    filterable_menu_test.cpp
    list_model_test.cpp
    list_view_test.cpp
    model_ref_test.cpp
    tui_bootstrap_test.cpp
    chat_model_test.cpp
    logo_generator_test.cpp
    logo_view_test.cpp
    cost_view_format_test.cpp
    cost_view_feed_test.cpp
    cost_view_spend_test.cpp
    mention_resolver_test.cpp
    mention_expansion_test.cpp
    openai_openrouter_test.cpp
    # The whole body against tests/data/openai_request/ (generic and openrouter).
    openai_request_golden_test.cpp
    openai_litellm_test.cpp
    openai_vllm_test.cpp
    openai_llamacpp_test.cpp
    openai_token_counter_test.cpp
    openai_deepseek_test.cpp
    anthropic_provider_test.cpp
    anthropic_token_counter_test.cpp
    anthropic_model_catalog_test.cpp
    anthropic_request_test.cpp
    anthropic_response_test.cpp
    anthropic_stream_test.cpp
    anthropic_error_mapping_test.cpp
    anthropic_variant_params_test.cpp
    auto_naming_test.cpp
    bash_background_test.cpp
    tasks_test.cpp
    metadata_modelsdev_test.cpp
    metadata_huggingface_test.cpp
    tool_ask_test.cpp
    tools_web_test.cpp
    tools_web_permission_test.cpp
    searxng_importer_test.cpp
    search_searxng_test.cpp
    brave_importer_test.cpp
    search_brave_test.cpp
    search_ateve_test.cpp
    decision_advisor_test.cpp
    tools_python_test.cpp
    # tools-windbg moved OUT of the bundled set into the user plugin repos
    # (see PLUGINS.md "User plugins"); its tests went with it.
    cost_tracker_test.cpp
    cost_tracker_budget_test.cpp
    cost_tracker_spend_test.cpp
    cost_tracker_project_test.cpp
    cost_tracker_provider_test.cpp
    cost_tracker_storage_test.cpp
    hooks_config_test.cpp
    hook_dispatcher_test.cpp
    hooks_tool_executor_test.cpp
    hooks_session_test.cpp
    service_registry_test.cpp
    mcp_plugin_test.cpp
    sdk_tools_plugin_test.cpp
    schema_form_test.cpp
    help_view_test.cpp
    theme_view_test.cpp
    selection_view_test.cpp
    session_view_test.cpp
    unit_tree_test.cpp
    session_status_test.cpp
    chat_surface_test.cpp
    code_blocks_test.cpp
    tools_panel_test.cpp
    consent_prompts_test.cpp
    task_worker_test.cpp
    model_selector_test.cpp
    mcp_view_test.cpp
    memory_view_test.cpp
    session_export_test.cpp)

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/mcp/include"
    "${CMAKE_SOURCE_DIR}/plugins/server/mcp"
    "${CMAKE_SOURCE_DIR}/plugins/server/sdk-tools"
    "${CMAKE_SOURCE_DIR}/plugins/client/mcp-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/memory-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/session-export"
    "${CMAKE_SOURCE_DIR}/plugins/client/config-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/help-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/theme-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/selection-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/session-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/session-status"
    "${CMAKE_SOURCE_DIR}/plugins/client/ui-kit"
    "${CMAKE_SOURCE_DIR}/plugins/client/consent-prompts"
    "${CMAKE_SOURCE_DIR}/plugins/client/prompt-editor"
    "${CMAKE_SOURCE_DIR}/plugins/client/tools-panel"
    "${CMAKE_SOURCE_DIR}/plugins/client/tab-bar"
    "${CMAKE_SOURCE_DIR}/plugins/client/notice-line"
    "${CMAKE_SOURCE_DIR}/plugins/client/chat-renderers"
    "${CMAKE_SOURCE_DIR}/plugins/client/chat-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/syntax-grammars"
    "${CMAKE_SOURCE_DIR}/plugins/client/markdown-md4c"
    "${CMAKE_SOURCE_DIR}/plugins/client/ask-view")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-fs")

# Every bundled plugin's permission spec is "<plugin>/permission.hpp" from
# here: the bare "permission.hpp" is ambiguous across the plugin dirs above.
target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/provider-openai"
    "${CMAKE_SOURCE_DIR}/plugins/server/provider-openai/include")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/provider-anthropic")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-bash")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/checklist"
    "${CMAKE_SOURCE_DIR}/plugins/server/tasks"
    "${CMAKE_SOURCE_DIR}/plugins/server/signals-message"
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-search"
    "${CMAKE_SOURCE_DIR}/plugins/server/tool-ask"
    "${CMAKE_SOURCE_DIR}/plugins/server/auto-naming"
    "${CMAKE_SOURCE_DIR}/plugins/server/repetition-guard"
    "${CMAKE_SOURCE_DIR}/plugins/server/cost-tracker"
    "${CMAKE_SOURCE_DIR}/plugins/server/memory"
    "${CMAKE_SOURCE_DIR}/plugins/client/cost-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/checklist-view"
    "${CMAKE_SOURCE_DIR}/plugins/client/tasks-view")

target_include_directories(minimal_tests PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-web"
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-web/include"
    "${CMAKE_SOURCE_DIR}/plugins/server/node/include"
    "${CMAKE_SOURCE_DIR}/plugins/server/search-searxng"
    "${CMAKE_SOURCE_DIR}/plugins/server/search-brave"
    "${CMAKE_SOURCE_DIR}/plugins/server/search-ateve"
    "${CMAKE_SOURCE_DIR}/plugins/server/tools-python"
    "${CMAKE_SOURCE_DIR}/plugins/server/decision-advisor"
    "${CMAKE_SOURCE_DIR}/plugins/server/skills"
    "${CMAKE_SOURCE_DIR}/plugins/server/skills/include"
    "${CMAKE_SOURCE_DIR}/plugins/server/compaction-structured"
    "${CMAKE_SOURCE_DIR}/plugins/server/tokens-estimate"
    "${CMAKE_SOURCE_DIR}/plugins/server/project-context"
    "${CMAKE_SOURCE_DIR}/plugins/server/permissions-brief"
    "${CMAKE_SOURCE_DIR}/plugins/client/logo")

# minimal::test_support is the test-dependency bundle: it carries server_core,
# which carries common publicly. Listing those again here is redundant and makes
# CMake emit libminimal_common.a twice on the link line (harmless, but the linker
# warns about it). Depend on the bundle.
# The one target that builds every test binary; defined before the fixtures,
# whose scaffolded plugin tests join it (minimal_add_user_plugin_test).
# minimal_tests already depends on its fixtures (fake servers, minimal-server,
# bundled plugins).
add_custom_target(minimal_test_binaries)
add_dependencies(minimal_test_binaries minimal_tests)
add_subdirectory(fixtures EXCLUDE_FROM_ALL)   # built via minimal_tests, not `all`
add_dependencies(minimal_tests
    fixture-good fixture-collision fixture-bad-abi fixture-minimal fixture-not-a-plugin
    fixture-throws fixture-throwing-name fixture-advisor decision-advisor-fixture fixture-service fixture-service-b
    fixture-hook
    fixture-lifecycle
    fixture-client fixture-client-exclusive fixture-client-partial-throw fixture-endpoint
    fixture-client-bad-abi fixture-client-throwing-name fixture-user fixture-user-macro
    fixture-project-commands
    fixture-config)
target_compile_definitions(minimal_tests PRIVATE
    MINIMAL_FIXTURE_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    MINIMAL_USER_FIXTURE_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixtures-deployed"
    MINIMAL_BUNDLED_DIR="${CMAKE_SOURCE_DIR}/bundled"
    MINIMAL_BUNDLED_SERVER_PLUGIN_DIR="${CMAKE_BINARY_DIR}/plugins/server"
    MINIMAL_EXAMPLES_DIR="${CMAKE_SOURCE_DIR}/examples"
    MINIMAL_DOCS_DIR="${CMAKE_SOURCE_DIR}/docs"
    MINIMAL_TESTS_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    MINIMAL_LOGO_PLUGIN="$<TARGET_FILE:minimal_logo>"
    MINIMAL_CONFIG_VIEW_PLUGIN="$<TARGET_FILE:minimal_config_view>"
    MINIMAL_HELP_VIEW_PLUGIN="$<TARGET_FILE:minimal_help_view>"
    MINIMAL_THEME_VIEW_PLUGIN="$<TARGET_FILE:minimal_theme_view>"
    MINIMAL_SELECTION_VIEW_PLUGIN="$<TARGET_FILE:minimal_selection_view>"
    MINIMAL_SESSION_VIEW_PLUGIN="$<TARGET_FILE:minimal_session_view>"
    MINIMAL_SESSION_EXPORT_PLUGIN="$<TARGET_FILE:minimal_session_export>"
    MINIMAL_SESSION_STATUS_PLUGIN="$<TARGET_FILE:minimal_session_status>"
    MINIMAL_UI_KIT_PLUGIN="$<TARGET_FILE:minimal_ui_kit>"
    MINIMAL_CONSENT_PROMPTS_PLUGIN="$<TARGET_FILE:minimal_consent_prompts>"
    MINIMAL_PROMPT_EDITOR_PLUGIN="$<TARGET_FILE:minimal_prompt_editor>"
    MINIMAL_CHAT_VIEW_PLUGIN="$<TARGET_FILE:minimal_chat_view>"
    MINIMAL_TASKS_VIEW_PLUGIN="$<TARGET_FILE:minimal_tasks_view>"
    MINIMAL_COST_VIEW_PLUGIN="$<TARGET_FILE:minimal_cost_view>"
    MINIMAL_CHECKLIST_VIEW_PLUGIN="$<TARGET_FILE:minimal_checklist_view>"
    MINIMAL_PROTO_DIR="${CMAKE_SOURCE_DIR}/proto"
    # The captured live Jev responses (fixtures/decision-advisor/): the
    # response-shape contract the advisor parses, kept as data not literals.
    DECISION_ADVISOR_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures/decision-advisor")

# The headless client is exercised as a real client here, so the test binary
# links it -- the E2E tier is the whole point of building the headless client first.
#
# SQLite3 comes in transitively via minimal::server_core (it links it PUBLIC --
# store's sqlite_util.hpp includes <sqlite3.h>), so it must NOT be named here as well: that puts
# libsqlite3.a on the link line twice and ld notes the duplicate. The
# session-store tests still see <sqlite3.h> and can build fixtures
# (a hand-crafted newer-version database) and assert on internals
# (integrity_check, journal_mode, sqlite_master) that SessionDatabase
# deliberately does not expose.
target_sources(minimal_tests PRIVATE support/test_main.cpp)
target_link_libraries(minimal_tests PRIVATE
    minimal::test_support
    minimal::client_core
    Catch2::Catch2
    # tools_search_test drives RE2 itself.
    minimal_re2)

# The bundled plugins' logic, linked directly rather than exercised through
# dlopen: each plugin's objects but its entry TU (the extern "C" symbols, which
# would collide across plugins) -- the same objects its module links, compiled
# once (cmake/MinimalPlugins.cmake). Their own libraries (RE2, tree-sitter,
# the schema validator, md4c, the grammars) come with them.
get_property(_minimal_plugin_impls GLOBAL PROPERTY MINIMAL_BUNDLED_PLUGIN_IMPLS)
target_link_libraries(minimal_tests PRIVATE ${_minimal_plugin_impls})

# Scripted stdio MCP server spawned by the MCP tests as a real child process
# (hand-rolled JSON-RPC, like the signal-channel fixture below).
add_executable(minimal_mcp_fake_server EXCLUDE_FROM_ALL support/mcp_fake_server.cpp)
target_link_libraries(minimal_mcp_fake_server PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(minimal_mcp_fake_server PRIVATE ${MINIMAL_WARNING_FLAGS})
add_dependencies(minimal_tests minimal_mcp_fake_server)
target_compile_definitions(minimal_tests PRIVATE
    MINIMAL_MCP_FAKE_SERVER="$<TARGET_FILE:minimal_mcp_fake_server>")

# The auto-spawn E2E test execs the REAL minimal-server binary (spawn -> serve
# -> idle reaper self-exit), so it needs its path and its build dependency.
add_dependencies(minimal_tests minimal-server)
target_compile_definitions(minimal_tests PRIVATE
    MINIMAL_SPAWN_TEST_SERVER="$<TARGET_FILE:minimal-server>")
# The headless E2E tests run the REAL `minimal run` against an in-process
# server: when it stays and what it exits with live in the binary.
add_dependencies(minimal_tests minimal)
target_compile_definitions(minimal_tests PRIVATE
    MINIMAL_HEADLESS_CLIENT="$<TARGET_FILE:minimal>")

# The tests load bundled plugins by path (the logo client plugin) and spawn a
# server whose startup loads the bundled server plugins by directory -- all
# runtime loads with no ordinary link dependency ordering them. Without this
# edge, a partial build (`--target minimal_tests`) pairs a fresh test binary
# with stale plugin .so files, and the ABI-tag guard fails the load: the logo
# tests dead-end on record.ok(), the spawn test on the server's fatal
# startup sanity check. The aggregate target is the freshness coupling.
add_dependencies(minimal_tests bundled_plugins)

# Scripted stdio SIGNAL-CHANNEL server, hand-rolled. Deterministic
# single-threaded emission.
add_executable(minimal_signal_channel_server EXCLUDE_FROM_ALL support/fake_signal_channel.cpp)
target_compile_options(minimal_signal_channel_server PRIVATE ${MINIMAL_WARNING_FLAGS})
add_dependencies(minimal_tests minimal_signal_channel_server)
target_compile_definitions(minimal_tests PRIVATE
    MINIMAL_SIGNAL_CHANNEL_SERVER="$<TARGET_FILE:minimal_signal_channel_server>")

# The http-side tests use httplib as an in-process streamable-http server
# fixture (support/fake_http_mcp_server.hpp).
find_package(httplib CONFIG REQUIRED)
target_link_libraries(minimal_tests PRIVATE httplib::httplib)
# CURLcode names for the curl-code -> HttpErrorKind mapping test (core links
# curl privately, so its headers do not reach the tests otherwise).
target_link_libraries(minimal_tests PRIVATE CURL::libcurl)
# zlib builds the gzip bodies the compression tests serve (curl itself
# depends on it, so it is always there).
find_package(ZLIB REQUIRED)
target_link_libraries(minimal_tests PRIVATE ZLIB::ZLIB)
# A loopback TLS server with a self-signed certificate, so the http client's
# TLS error messages are tested against a real handshake. OpenSSL is already
# in the dependency graph (curl, grpc); the server needs 3.0's key API
# (EVP_EC_gen). Without it, or with an older one, those tests compile out.
find_package(OpenSSL 3.0 QUIET)
if(OpenSSL_FOUND)
    target_link_libraries(minimal_tests PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(minimal_tests PRIVATE MINIMAL_TEST_HAVE_OPENSSL=1)
endif()

# TSAN_OPTIONS suppresses the uninstrumented system-libsqlite3 races the
# multi-process E2E tests trigger (see tests/tsan.supp); ignored by non-TSan
# builds, where nothing reads the variable.
catch_discover_tests(minimal_tests
    PROPERTIES ENVIRONMENT "TSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/tests/tsan.supp")

target_compile_options(minimal_tests PRIVATE ${MINIMAL_WARNING_FLAGS})

# Third-party and standard headers most test TUs parse, precompiled once. Never
# a project header: those change with most commits, and every test TU would
# recompile with the PCH. ccache needs sloppiness=pch_defines,time_macros to
# cache the TUs that use it (CI sets it; see BUILD.md for local use), plus,
# for GCC, -fpch-preprocess (CMake injects the PCH with -include) and, for
# Clang, a PCH without the embedded header timestamps.
target_precompile_headers(minimal_tests PRIVATE
    <catch2/catch_test_macros.hpp>
    <catch2/matchers/catch_matchers_string.hpp>
    <nlohmann/json.hpp>
    <spdlog/spdlog.h>
    <algorithm>
    <atomic>
    <chrono>
    <filesystem>
    <fstream>
    <functional>
    <map>
    <memory>
    <mutex>
    <optional>
    <string>
    <thread>
    <vector>)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(minimal_tests PRIVATE -fpch-preprocess)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(minimal_tests PRIVATE "SHELL:-Xclang -fno-pch-timestamp")
endif()

# Live MCP smoke test against a real MCP server (stdio + streamable-http).
# Opt-in: OFF by default so CI never builds or runs it; when ON, a missing
# server is a FAIL, not a skip -- it is a hard requirement where enabled.
option(MINIMAL_ENABLE_LIVE_MCP_TESTS
       "Build the live MCP smoke test (needs 'gateway' on PATH or MINIMAL_MCP_LIVE_SERVER)" OFF)
if(MINIMAL_ENABLE_LIVE_MCP_TESTS)
    add_executable(minimal_mcp_live_test EXCLUDE_FROM_ALL mcp_live_test.cpp)
    target_sources(minimal_mcp_live_test PRIVATE support/test_main.cpp
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/mcp_client_manager.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/mcp_connection.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/mcp_tool.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/env_interpolation.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/naming.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/signal_protocol.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/mcps_config.cpp"
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/channels_config.cpp")
    target_include_directories(minimal_mcp_live_test PRIVATE
        "${CMAKE_SOURCE_DIR}/plugins/server/mcp/include")
    target_link_libraries(minimal_mcp_live_test PRIVATE
        minimal::test_support
        Catch2::Catch2)
    target_compile_options(minimal_mcp_live_test PRIVATE ${MINIMAL_WARNING_FLAGS})
    catch_discover_tests(minimal_mcp_live_test)
endif()

if(MINIMAL_ENABLE_LIVE_MCP_TESTS)
    add_dependencies(minimal_test_binaries minimal_mcp_live_test)
endif()

# Config seeding is CMake, so its test is CMake. Reimplementing the copy in C++
# to test it would assert that two copies of the logic agree -- which is the
# class of bug this arrangement exists to avoid.
add_test(NAME seed_config
         COMMAND "${CMAKE_COMMAND}"
                 -DSEED_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/SeedConfig.cmake
                 -DBUNDLED_DIR=${CMAKE_SOURCE_DIR}/bundled
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/seed_config_work
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/seed_config_test.cmake")

# And for the install's migration step (cmake/MigrateConfig.cmake), with this
# build's server: it decides on the server's own dry run, and refreshes the
# untouched bundled files before it migrates.
add_test(NAME migrate_config
         COMMAND "${CMAKE_COMMAND}"
                 -DMIGRATE_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/MigrateConfig.cmake
                 -DSERVER=$<TARGET_FILE:minimal-server>
                 -DBUNDLED_DIR=${CMAKE_SOURCE_DIR}/bundled
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/migrate_config_work
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/migrate_config_test.cmake")
set_tests_properties(migrate_config PROPERTIES TIMEOUT 300)

# Same arrangement for the user-plugin deploy step (cmake/DeployUserPlugin.cmake):
# its logic is CMake, so its test is CMake.
add_test(NAME deploy_user_plugin
         COMMAND "${CMAKE_COMMAND}"
                 -DDEPLOY_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/DeployUserPlugin.cmake
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/deploy_user_plugin_work
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/deploy_user_plugin_test.cmake")

# And for the scaffold script's create mode (scripts/new-plugin.sh): the
# files it writes, with the name substituted. The templates it copies are
# built and tested as fixtures (tests/fixtures, scaffold-server and
# scaffold-client).
add_test(NAME new_plugin_scaffold
         COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/new_plugin_test.sh"
                 "${CMAKE_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/new_plugin_work")

# And for the prune of bundled plugins a build no longer ships
# (cmake/PruneBundledPlugins.cmake).
add_test(NAME prune_bundled_plugins
         COMMAND "${CMAKE_COMMAND}"
                 -DPRUNE_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/PruneBundledPlugins.cmake
                 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/prune_bundled_plugins_work
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/prune_bundled_plugins_test.cmake")

# And for the git revision in the plugin ABI tag (cmake/GitRevision.cmake):
# a commit or checkout reconfigures, in a plain clone and a linked worktree.
find_package(Git QUIET)
if(Git_FOUND)
    add_test(NAME git_revision
             COMMAND "${CMAKE_COMMAND}"
                     -DMODULE=${CMAKE_SOURCE_DIR}/cmake/GitRevision.cmake
                     -DGIT=${GIT_EXECUTABLE}
                     -DGENERATOR=${CMAKE_GENERATOR}
                     -DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}
                     -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/git_revision_work
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/git_revision_test.cmake")
endif()

# Layering of src/server/<module>: an include from a module that may not depend
# on its target fails here (scripts/check_module_deps.py has the layer table).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME module_deps
             COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_module_deps.py"
                     "${CMAKE_SOURCE_DIR}")
    # No hidden judgment calls (ARCHITECTURE.md "Policy constants"): every
    # number is a cited fact, a written derivation, or a policy.hpp entry.
    # Needs clang-tidy (LLVM); skipped where it is not installed.
    find_program(MINIMAL_CLANG_TIDY NAMES clang-tidy
                 HINTS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin)
    if(MINIMAL_CLANG_TIDY)
        add_test(NAME policy_constants
                 COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_policy_constants.py"
                         --build-dir "${CMAKE_BINARY_DIR}")
        # clang-tidy over the whole tree: minutes on a 2-core CI runner.
        set_tests_properties(policy_constants PROPERTIES TIMEOUT 900)
    endif()
    # Core + one provider is a working harness, and every bundled plugin can be
    # disabled alone (tests/plugin_matrix_test.py, against the real binaries).
    add_test(NAME plugin_matrix
             COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/plugin_matrix_test.py"
                     $<TARGET_FILE:minimal-server> $<TARGET_FILE:minimal>
                     "${CMAKE_BINARY_DIR}/plugins/server"
                     "${CMAKE_SOURCE_DIR}/cmake/SeedConfig.cmake" "${CMAKE_SOURCE_DIR}/bundled")
    set_tests_properties(plugin_matrix PROPERTIES TIMEOUT 600)
    # Every bundled plugin's permission defaults live in its permission.hpp and
    # its README names them (scripts/check_permission_specs.py).
    add_test(NAME permission_specs
             COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_permission_specs.py"
                     "${CMAKE_SOURCE_DIR}")
    # Plugins include only the SDK (scripts/sdk_headers.txt) or their own headers.
    add_test(NAME plugin_conformance
             COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/check_module_deps.py"
                     --plugins "${CMAKE_SOURCE_DIR}")
    # The checker against fixture trees: each contract-header rule
    # (minimal/ext/<host>/, USES) fails when broken, not only passes the tree.
    add_test(NAME plugin_conformance_rules
             COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/check_module_deps_test.py"
                     "${CMAKE_SOURCE_DIR}/scripts/check_module_deps.py")
endif()
