# Real .so fixtures. A loader cannot be honestly tested without loading
# something: ABI-tag rejection, symbol lookup, and dlopen failure modes are all
# invisible to a mock. Each links minimal_plugin_abi_tag, the build-defined tag
# MINIMAL_[CLIENT_]PLUGIN_ABI_SYMBOLS reads, as every plugin does.
function(minimal_add_fixture_plugin name source)
    add_library(${name} MODULE ${source})
    target_link_libraries(${name} PRIVATE minimal::server_core minimal_plugin_abi_tag)
    target_compile_options(${name} PRIVATE ${MINIMAL_WARNING_FLAGS})
    set_target_properties(${name} PROPERTIES
        PREFIX "" OUTPUT_NAME "${name}" SUFFIX ".so"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

# The CLIENT twin: links the SHARED client core (one copy in memory, ordinary
# symbol resolution -- the same reason the server fixtures link server core).
function(minimal_add_client_fixture_plugin name source)
    add_library(${name} MODULE ${source})
    target_link_libraries(${name} PRIVATE minimal::client_core minimal_plugin_abi_tag)
    target_compile_options(${name} PRIVATE ${MINIMAL_WARNING_FLAGS})
    set_target_properties(${name} PROPERTIES
        PREFIX "" OUTPUT_NAME "${name}" SUFFIX ".so"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

minimal_add_fixture_plugin(fixture-good        fixture_good.cpp)
minimal_add_fixture_plugin(fixture-collision   fixture_collision.cpp)
minimal_add_fixture_plugin(fixture-bad-abi     fixture_bad_abi.cpp)
minimal_add_fixture_plugin(fixture-minimal     fixture_minimal.cpp)
minimal_add_fixture_plugin(fixture-not-a-plugin fixture_not_a_plugin.cpp)
minimal_add_fixture_plugin(fixture-throws    fixture_throws.cpp)
minimal_add_fixture_plugin(fixture-throwing-name fixture_throwing_name.cpp)
minimal_add_fixture_plugin(fixture-advisor    fixture_advisor.cpp)
# The decision-advisor E2E: the REAL DecisionAdvisor (the plugin's own objects,
# its _impl) behind a fixture .so, so the session_service E2E loads shipped
# code through the real loader rather than a hand-rolled advisor.
minimal_add_fixture_plugin(decision-advisor-fixture fixture_decision_advisor.cpp)
target_link_libraries(decision-advisor-fixture PRIVATE decision-advisor_impl)
target_include_directories(decision-advisor-fixture PRIVATE
    "${CMAKE_SOURCE_DIR}/plugins/server/decision-advisor")
target_compile_definitions(decision-advisor-fixture PRIVATE
    DECISION_ADVISOR_BUNDLED_FILE="${CMAKE_SOURCE_DIR}/bundled/decision-advisor.json")
minimal_add_fixture_plugin(fixture-service    fixture_service.cpp)
minimal_add_fixture_plugin(fixture-service-b  fixture_service_b.cpp)
minimal_add_fixture_plugin(fixture-hook       fixture_hook.cpp)
minimal_add_fixture_plugin(fixture-lifecycle  fixture_lifecycle.cpp)
minimal_add_fixture_plugin(fixture-endpoint   fixture_endpoint.cpp)
minimal_add_fixture_plugin(fixture-project-commands fixture_project_commands.cpp)
minimal_add_fixture_plugin(fixture-config     fixture_config.cpp)

minimal_add_client_fixture_plugin(fixture-client           fixture_client_good.cpp)
minimal_add_client_fixture_plugin(fixture-client-exclusive fixture_client_exclusive.cpp)
minimal_add_client_fixture_plugin(fixture-client-partial-throw fixture_client_partial_throw.cpp)
minimal_add_client_fixture_plugin(fixture-client-bad-abi   fixture_client_bad_abi.cpp)
minimal_add_client_fixture_plugin(fixture-client-throwing-name fixture_client_throwing_name.cpp)

# The USER-plugin path: the same well-formed fixture source, built through
# minimal_add_user_plugin -- the function user plugin trees register with --
# with the deploy dir pointed INSIDE the build tree, so the suite never writes
# into a developer's real config dir. Proves the user function produces a
# loadable artifact from a config-dir-shaped location (plugin_loader_test
# loads the deployed copy), and that the POST_BUILD deploy step fires on a
# normal build.
set(MINIMAL_USER_PLUGIN_KIND server)
# CMAKE_CURRENT_BINARY_DIR here is <build>/tests/fixtures; the deployed copy
# is asserted (and loaded) at <build>/tests/fixtures-deployed by
# plugin_loader_test, so anchor to the top build dir.
minimal_add_user_plugin(fixture-user
    DEPLOY_DIR "${CMAKE_BINARY_DIR}/tests/fixtures-deployed"
    fixture_good.cpp)
target_compile_definitions(fixture-user PRIVATE FIXTURE_GOOD_STEM="fixture-user")
# Built the user-plugin way, but our own source: the MINIMAL_WERROR gate that
# minimal_add_user_plugin leaves out applies (here and to the twin below).
target_compile_options(fixture-user PRIVATE ${MINIMAL_WARNING_FLAGS})
# And a user plugin that reports its tag through MINIMAL_PLUGIN_ABI_SYMBOLS:
# it links only if minimal_add_user_plugin links the build-defined tag.
minimal_add_user_plugin(fixture-user-macro
    DEPLOY_DIR "${CMAKE_BINARY_DIR}/tests/fixtures-deployed"
    fixture_minimal.cpp)
target_compile_options(fixture-user-macro PRIVATE ${MINIMAL_WARNING_FLAGS})
unset(MINIMAL_USER_PLUGIN_KIND)

# The scaffold scripts/new-plugin.sh writes, built and tested end to end: each
# template configured as the script substitutes it (@PLUGIN_NAME@ is CMake's
# @VAR@ syntax too) and registered through its own CMakeLists --
# minimal_add_user_plugin and minimal_add_user_plugin_test -- with the deploy
# dir shadowed into the build tree, so the suite never writes into a
# developer's config dir. The scaffolded Catch2 tests run in ctest (label
# user-plugin): a template that stops compiling or passing fails here.
set(MINIMAL_USER_PLUGIN_DEPLOY_DIR "${CMAKE_BINARY_DIR}/tests/scaffold-deployed")
foreach(_kind IN ITEMS server client)
    set(PLUGIN_NAME "scaffold-${_kind}")
    set(_scaffold "${CMAKE_CURRENT_BINARY_DIR}/scaffold/${PLUGIN_NAME}")
    file(GLOB _template_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/templates/${_kind}-plugin/*")
    foreach(_file IN LISTS _template_files)
        cmake_path(GET _file FILENAME _file_name)
        configure_file("${_file}" "${_scaffold}/${_file_name}" @ONLY)
    endforeach()
    set(MINIMAL_USER_PLUGIN_KIND ${_kind})
    add_subdirectory("${_scaffold}" "${CMAKE_CURRENT_BINARY_DIR}/scaffold-build/${PLUGIN_NAME}")
    unset(MINIMAL_USER_PLUGIN_KIND)
    # The templates are our own code: the MINIMAL_WERROR gate applies to them.
    target_compile_options(${PLUGIN_NAME}_objects PRIVATE ${MINIMAL_WARNING_FLAGS})
    target_compile_options(${PLUGIN_NAME}-tests PRIVATE ${MINIMAL_WARNING_FLAGS})
    # The module too: the test links its objects, not the module.
    add_dependencies(minimal_test_binaries ${PLUGIN_NAME})
endforeach()
unset(MINIMAL_USER_PLUGIN_DEPLOY_DIR)
unset(PLUGIN_NAME)
