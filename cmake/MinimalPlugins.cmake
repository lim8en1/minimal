# Plugin construction helpers -- the BUNDLED pair and the USER twin.
#
# One module so the two deployment semantics sit side by side and diff
# cleanly. Bundled plugins install into the plugin dir of the install prefix
# (provenance "bundled": default enabled, failure fatal). User plugins deploy
# at BUILD time into the config dir's user plugin dirs (provenance "user":
# default disabled, failure warns) -- provenance is decided by discovery dir,
# which is why minimal_add_user_plugin deliberately has NO install() rule:
# installing into MINIMAL_PLUGIN_INSTALL_DIR would silently flip a user
# plugin to bundled provenance.
#
# Included once from the top-level CMakeLists; the functions are then visible
# everywhere below, including add_subdirectory'd user plugin trees under
# user-plugins/{server,client}/ (see the user-plugins stanza there).

include_guard(GLOBAL)

set(MINIMAL_DEPLOY_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/DeployUserPlugin.cmake")
# Where a USES <host> is looked up (minimal_add_plugin below).
get_filename_component(MINIMAL_SERVER_PLUGIN_SOURCE_DIR
                       "${CMAKE_CURRENT_LIST_DIR}/../plugins/server" ABSOLUTE)

# RPATH from each bundled plugin's install location back to the shared
# library directory holding the core it links against, computed rather than a
# hardcoded "../../../../" hop count: that assumes CMAKE_INSTALL_LIBDIR is a
# single path component, which GNUInstallDirs violates on Debian/Ubuntu
# multiarch (lib/x86_64-linux-gnu) and any other multi-segment libdir --
# file(RELATIVE_PATH) stays correct regardless of how many components either
# side has.
function(_minimal_plugin_rpath_to_libdir install_dir_var out_var)
    if(IS_ABSOLUTE "${${install_dir_var}}")
        set(_from "${${install_dir_var}}")
    else()
        set(_from "${CMAKE_INSTALL_PREFIX}/${${install_dir_var}}")
    endif()
    file(RELATIVE_PATH _rel "${_from}" "${CMAKE_INSTALL_FULL_LIBDIR}")
    set(${out_var} "${_rel}" PARENT_SCOPE)
endfunction()

_minimal_plugin_rpath_to_libdir(MINIMAL_PLUGIN_INSTALL_DIR MINIMAL_PLUGIN_RPATH_TO_LIBDIR)
_minimal_plugin_rpath_to_libdir(MINIMAL_CLIENT_PLUGIN_INSTALL_DIR
                                 MINIMAL_CLIENT_PLUGIN_RPATH_TO_LIBDIR)

# The twin hop from lib/ DOWN into the GATHERED third-party libraries' install
# location (MINIMAL_RUNTIME_DEP_INSTALL_DIR, lib/minimal/runtime). Appended to
# every INSTALL_RPATH in the tree: a gathered library's own @rpath dependency
# (libgrpc++ -> libprotobuf, libcurl -> libssl) must be reachable from every
# object that links it -- DT_RPATH on Linux covers a dependency's own
# dependencies; macOS consults the loading object's full rpath list.
#
# Computed, not hardcoded, for the same multiarch reason as the helper above
# (libdir may be lib/x86_64-linux-gnu; the hop is a downward RELATIVE_PATH
# from CMAKE_INSTALL_FULL_LIBDIR into MINIMAL_RUNTIME_DEP_INSTALL_DIR).
function(_minimal_libdir_to_runtime_dep_rpath out_var)
    file(RELATIVE_PATH _rel
         "${CMAKE_INSTALL_FULL_LIBDIR}"
         "${CMAKE_INSTALL_PREFIX}/${MINIMAL_RUNTIME_DEP_INSTALL_DIR}")
    set(${out_var} "${_rel}" PARENT_SCOPE)
endfunction()

_minimal_libdir_to_runtime_dep_rpath(MINIMAL_LIBDIR_TO_RUNTIME_DEP_RPATH)

# --- Bundled -----------------------------------------------------------------

# A bundled plugin is two targets: the MODULE (<name>) compiled from its entry
# TU -- the FIRST source listed, the one invoking
# MINIMAL_[CLIENT_]PLUGIN_ABI_SYMBOLS -- and <name>_impl, an OBJECT library of
# the rest, linked into the module. The test binary links every _impl too
# (MINIMAL_BUNDLED_PLUGIN_IMPLS, tests/), so each plugin source compiles once,
# not once for the .so and again for the tests; the entry TUs stay out of it,
# their C symbols would collide across plugins.
#
# The compile settings a plugin's CMakeLists adds to <name> after the call
# (include dirs, definitions, options, features, the standard) and its
# libraries are copied onto <name>_impl at the end of the plugin's directory,
# so both halves compile alike. PRIVATE: the test binary gets the libraries
# to link, not the include paths. Sources added to <name> later stay in the
# module alone.
#
# <abi_macro> is the kind's macro: a line invoking it, not a comment naming it
# or the other kind's, marks the entry TU.
function(_minimal_plugin_impl name abi_macro entry)
    cmake_path(ABSOLUTE_PATH entry BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
               OUTPUT_VARIABLE _entry_path)
    file(STRINGS "${_entry_path}" _abi_symbols REGEX "^[ \t]*${abi_macro}\\(")
    if(NOT _abi_symbols)
        message(FATAL_ERROR
            "plugin ${name}: the first source, ${entry}, must be its entry TU -- the one "
            "invoking ${abi_macro}")
    endif()
    if(NOT ARGN)
        return()
    endif()
    add_library(${name}_impl OBJECT ${ARGN})
    set_target_properties(${name}_impl PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(${name} PRIVATE ${name}_impl)
    set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_PLUGIN_IMPLS "${name}_impl")
    cmake_language(EVAL CODE
        "cmake_language(DEFER CALL _minimal_plugin_impl_settings [[${name}]])")
endfunction()

function(_minimal_plugin_impl_settings name)
    foreach(property IN ITEMS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS
                              COMPILE_FEATURES CXX_STANDARD CXX_STANDARD_REQUIRED
                              CXX_EXTENSIONS)
        get_target_property(_value ${name} ${property})
        if(NOT _value STREQUAL "_value-NOTFOUND")
            set_property(TARGET ${name}_impl PROPERTY ${property} "${_value}")
        endif()
    endforeach()
    get_target_property(_libraries ${name} LINK_LIBRARIES)
    list(REMOVE_ITEM _libraries ${name}_impl minimal_plugin_abi_tag)
    target_link_libraries(${name}_impl PRIVATE ${_libraries})
endfunction()

# minimal_add_plugin(<name> [DISABLED_BY_DEFAULT] <entry> <sources>... [USES <host>...])
#
# <entry>: the TU invoking MINIMAL_PLUGIN_ABI_SYMBOLS (plugin.cpp); <sources>
# are compiled once, into <name>_impl (see _minimal_plugin_impl above).
#
# DISABLED_BY_DEFAULT: the plugin ships present but off until the operator
# enables it in plugins.json (it spends tokens or sends data on its own
# initiative). Expressed as a marker file beside the module, which discovery
# checks (common::kDisabledByDefaultSuffix) -- so the host carries no list of
# plugin names.
function(_minimal_plugin_disabled_marker name install_dir)
    set(marker "${name}.disabled-by-default")
    file(GENERATE OUTPUT "$<TARGET_FILE_DIR:${name}>/${marker}" CONTENT "")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${marker}.install" CONTENT "")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${marker}.install"
        DESTINATION "${install_dir}" RENAME "${marker}")
endfunction()

# USES <host>...: the plugin builds against another bundled plugin's CONTRACT
# headers -- the abstract, header-only interfaces a host ships under
# plugins/server/<host>/include/minimal/ext/<host>/ (a provider-openai dialect,
# a tools-web search backend). Adds that include directory, nothing else: the
# binding is the ServiceRegistry at run time, never a link. Sources come
# before the keywords (cmake_parse_arguments takes everything after USES as
# host names), and a name that is not a host exporting contracts is an error
# here. scripts/check_module_deps.py --plugins reads the same USES list from
# this call to allow the includes (ctest plugin_conformance).
function(minimal_add_plugin name)
    cmake_parse_arguments(PARSE_ARGV 1 map "DISABLED_BY_DEFAULT" "" "USES")
    list(POP_FRONT map_UNPARSED_ARGUMENTS _entry)
    add_library(${name} MODULE ${_entry})
    target_link_libraries(${name} PRIVATE minimal::server_core minimal_plugin_abi_tag)
    _minimal_plugin_impl(${name} MINIMAL_PLUGIN_ABI_SYMBOLS ${_entry} ${map_UNPARSED_ARGUMENTS})
    target_compile_options(${name} PRIVATE ${MINIMAL_WARNING_FLAGS})
    set_target_properties(${name} PROPERTIES PREFIX "" OUTPUT_NAME "${name}")
    foreach(host IN LISTS map_USES)
        set(_host_include "${MINIMAL_SERVER_PLUGIN_SOURCE_DIR}/${host}/include")
        if(NOT IS_DIRECTORY "${_host_include}/minimal/ext/${host}")
            message(FATAL_ERROR
                "minimal_add_plugin(${name}): USES '${host}', but no bundled plugin of that "
                "name exports contract headers (${_host_include}/minimal/ext/${host}/); "
                "list sources before USES")
        endif()
        target_include_directories(${name} PRIVATE "${_host_include}")
    endforeach()
    # A HOST: its own sources reach its contracts by the same path its
    # consumers do. The contracts are not installed: they include the SDK,
    # which is not installed either, so an extension builds in this tree.
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/minimal/ext")
        target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    endif()

    # Membership in the bundled-plugins aggregate (plugins/CMakeLists.txt):
    # these plugins are loaded at RUNTIME by directory, so no ordinary link
    # dependency couples their freshness to the host binaries. The aggregate
    # target is that coupling -- a consumer depending on it (minimal-server,
    # the tests) can never pair a freshly built host with stale plugins, the
    # exact state the ABI-tag guard then refuses at load (fatally, server
    # startup).
    set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_PLUGIN_TARGETS "${name}")
    # What this build ships, per kind, for the prune of the ones it no
    # longer does (cmake/PruneBundledPlugins.cmake, plugins/CMakeLists.txt).
    set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_SERVER_PLUGINS "${name}")
    if(map_DISABLED_BY_DEFAULT)
        set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_SERVER_DISABLED "${name}")
    endif()

    if(APPLE)
        set_target_properties(${name} PROPERTIES
            INSTALL_RPATH "@loader_path/${MINIMAL_PLUGIN_RPATH_TO_LIBDIR};@loader_path/${MINIMAL_PLUGIN_RPATH_TO_LIBDIR}/${MINIMAL_LIBDIR_TO_RUNTIME_DEP_RPATH}")
    else()
        set_target_properties(${name} PROPERTIES
            INSTALL_RPATH "$ORIGIN/${MINIMAL_PLUGIN_RPATH_TO_LIBDIR};$ORIGIN/${MINIMAL_PLUGIN_RPATH_TO_LIBDIR}/${MINIMAL_LIBDIR_TO_RUNTIME_DEP_RPATH}")
    endif()

    # The runtime-dependency set: a plugin may link a shared dependency the
    # cores do not (tools-search -> re2, tools-bash -> tree-sitter), and that
    # library has to be installed into lib/ too. See the top-level install.
    install(TARGETS ${name}
        RUNTIME_DEPENDENCY_SET minimal_runtime_deps
        LIBRARY DESTINATION "${MINIMAL_PLUGIN_INSTALL_DIR}")
    minimal_strip_debug_info(${name} "${MINIMAL_PLUGIN_INSTALL_DIR}")
    if(map_DISABLED_BY_DEFAULT)
        _minimal_plugin_disabled_marker(${name} "${MINIMAL_PLUGIN_INSTALL_DIR}")
    endif()
endfunction()

# The client twin: MODULE, links the SHARED minimal::client_core (one copy in
# memory, ordinary symbol resolution -- see the linkage history in
# plugins/CMakeLists.txt), installs into the client plugin tree -- a SIBLING of
# the server's above (plugins/client vs plugins/server), same depth, same
# RPATH hop count. The same <entry> <sources>... split into <name>_impl.
function(minimal_add_client_plugin name entry)
    add_library(${name} MODULE ${entry})
    target_link_libraries(${name} PRIVATE minimal::client_core minimal_plugin_abi_tag)
    _minimal_plugin_impl(${name} MINIMAL_CLIENT_PLUGIN_ABI_SYMBOLS ${entry} ${ARGN})
    target_compile_options(${name} PRIVATE ${MINIMAL_WARNING_FLAGS})
    set_target_properties(${name} PROPERTIES PREFIX "" OUTPUT_NAME "${name}")

    # Same aggregate membership as the server twin above (see it).
    set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_PLUGIN_TARGETS "${name}")
    set_property(GLOBAL APPEND PROPERTY MINIMAL_BUNDLED_CLIENT_PLUGINS "${name}")

    if(APPLE)
        set_target_properties(${name} PROPERTIES
            INSTALL_RPATH "@loader_path/${MINIMAL_CLIENT_PLUGIN_RPATH_TO_LIBDIR};@loader_path/${MINIMAL_CLIENT_PLUGIN_RPATH_TO_LIBDIR}/${MINIMAL_LIBDIR_TO_RUNTIME_DEP_RPATH}")
    else()
        set_target_properties(${name} PROPERTIES
            INSTALL_RPATH "$ORIGIN/${MINIMAL_CLIENT_PLUGIN_RPATH_TO_LIBDIR};$ORIGIN/${MINIMAL_CLIENT_PLUGIN_RPATH_TO_LIBDIR}/${MINIMAL_LIBDIR_TO_RUNTIME_DEP_RPATH}")
    endif()

    install(TARGETS ${name}
        RUNTIME_DEPENDENCY_SET minimal_runtime_deps
        LIBRARY DESTINATION "${MINIMAL_CLIENT_PLUGIN_INSTALL_DIR}")
    minimal_strip_debug_info(${name} "${MINIMAL_CLIENT_PLUGIN_INSTALL_DIR}")
endfunction()

# --- User --------------------------------------------------------------------

# Where user plugins deploy: the CONFIG DIR (the function appends plugins/ or
# client-plugins/ per kind). Resolved once at configure time, in the same
# order common::ConfigDir() (src/common/config_paths.cpp) and SeedConfig.cmake
# use. Unlike the runtime, a RELATIVE XDG_CONFIG_HOME is rejected here too --
# the runtime rejects it, so deploying there would build plugins the server
# would never look for. The cache variable is also the test seam.
if(NOT DEFINED MINIMAL_USER_PLUGIN_DEPLOY_DIR)
    set(_mup_config "")
    if(DEFINED ENV{MINIMAL_CONFIG_DIR} AND NOT "$ENV{MINIMAL_CONFIG_DIR}" STREQUAL "")
        set(_mup_config "$ENV{MINIMAL_CONFIG_DIR}")
    elseif(DEFINED ENV{XDG_CONFIG_HOME} AND NOT "$ENV{XDG_CONFIG_HOME}" STREQUAL "")
        set(_mup_xdg "$ENV{XDG_CONFIG_HOME}")
        if(IS_ABSOLUTE "${_mup_xdg}")
            cmake_path(APPEND _mup_xdg "minimal" OUTPUT_VARIABLE _mup_config)
            cmake_path(NORMAL_PATH _mup_config)
        endif()
        unset(_mup_xdg)
    endif()
    if(_mup_config STREQUAL "")
        if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
            set(_mup_config "$ENV{HOME}/.config/minimal")
        endif()
    endif()
    set(MINIMAL_USER_PLUGIN_DEPLOY_DIR "${_mup_config}"
        CACHE PATH "Config dir user plugins deploy into (plugins/, client-plugins/)")
    unset(_mup_config)
endif()

function(_minimal_user_warning_flags out_var)
    set(_flags ${MINIMAL_WARNING_FLAGS})
    list(REMOVE_ITEM _flags -Werror)
    set(${out_var} ${_flags} PARENT_SCOPE)
endfunction()

# At the end of the plugin's directory, what its CMakeLists added to <name>
# after the call -- sources, compile settings, libraries -- moves onto
# <name>_objects, so the module and its test link the same objects compiled
# alike.
set(_MINIMAL_USER_PLUGIN_COPIED_PROPERTIES
    INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FEATURES
    CXX_STANDARD CXX_STANDARD_REQUIRED CXX_EXTENSIONS)

function(_minimal_user_plugin_settings name)
    get_target_property(_sources ${name} SOURCES)
    if(_sources)
        set_property(TARGET ${name} PROPERTY SOURCES "")
        target_sources(${name}_objects PRIVATE ${_sources})
    endif()
    foreach(property IN LISTS _MINIMAL_USER_PLUGIN_COPIED_PROPERTIES)
        get_target_property(_value ${name} ${property})
        if(NOT _value STREQUAL "_value-NOTFOUND")
            set_property(TARGET ${name}_objects PROPERTY ${property} "${_value}")
        endif()
    endforeach()
    get_target_property(_libraries ${name} LINK_LIBRARIES)
    list(REMOVE_ITEM _libraries ${name}_objects minimal_plugin_abi_tag)
    target_link_libraries(${name}_objects PRIVATE ${_libraries})
endfunction()

# The test's half, deferred to the end of the test's own directory: the
# plugin's compile settings and libraries, added to the test's own, because
# the test includes the plugin's headers and they may include those
# libraries'. The core comes with the test SDK target.
function(_minimal_user_plugin_test_settings name)
    foreach(property IN LISTS _MINIMAL_USER_PLUGIN_COPIED_PROPERTIES)
        get_target_property(_value ${name} ${property})
        if(_value STREQUAL "_value-NOTFOUND")
            continue()
        endif()
        if(property MATCHES "^CXX_")
            set_property(TARGET ${name}-tests PROPERTY ${property} "${_value}")
        else()
            set_property(TARGET ${name}-tests APPEND PROPERTY ${property} "${_value}")
        endif()
    endforeach()
    get_target_property(_libraries ${name} LINK_LIBRARIES)
    list(REMOVE_ITEM _libraries ${name}_objects minimal_plugin_abi_tag
                                minimal::server_core minimal::client_core)
    target_link_libraries(${name}-tests PRIVATE ${_libraries})
endfunction()

# The USER twin of the bundled pair. One function for both kinds: the kind is
# decided by WHICH user-plugins/ subtree the registration came from
# (MINIMAL_USER_PLUGIN_KIND, set by the top-level stanza before
# add_subdirectory) -- so a plugin's CMakeLists.txt is the same one-liner on
# either side, and a plugin repo holding both server and client plugins
# registers one directory per plugin, in the right subtree.
#
# Deployment is a POST_BUILD copy into <config>/plugins/ (server) or
# <config>/client-plugins/ (client) -- automatic, so a rebuilt plugin is never
# left stale against the harness the ABI tag was baked from. It OVERWRITES the
# previous build and NEVER prunes: the user plugin dir is also the documented
# drop location for by-hand installs, so the deploy step must not delete
# files it did not produce. Enablement stays a manual plugins.json edit;
# user plugins default disabled, and that is a trust boundary, not friction.
function(minimal_add_user_plugin name)
    cmake_parse_arguments(PARSE_ARGV 1 mup "" "DEPLOY_DIR" "")
    if(NOT DEFINED MINIMAL_USER_PLUGIN_KIND)
        message(FATAL_ERROR
            "minimal_add_user_plugin(${name}): MINIMAL_USER_PLUGIN_KIND is not set; "
            "register user plugins only through the user-plugins/{server,client} tree "
            "(or set the kind explicitly in tests)")
    endif()
    if(MINIMAL_USER_PLUGIN_KIND STREQUAL "server")
        set(_core minimal::server_core)
        set(_deploy_subdir "plugins")
    elseif(MINIMAL_USER_PLUGIN_KIND STREQUAL "client")
        if(NOT TARGET minimal::client_core)
            message(FATAL_ERROR
                "minimal_add_user_plugin(${name}): kind is 'client' but the client core "
                "does not exist (MINIMAL_BUILD_CLIENT=OFF)")
        endif()
        set(_core minimal::client_core)
        set(_deploy_subdir "client-plugins")
    else()
        message(FATAL_ERROR
            "minimal_add_user_plugin(${name}): unknown kind '${MINIMAL_USER_PLUGIN_KIND}' "
            "(expected 'server' or 'client')")
    endif()

    # Every source, the entry TU included, compiles once into <name>_objects,
    # which the MODULE links: a test of the plugin (minimal_add_user_plugin_test
    # below) links the same objects and calls the real registration hooks.
    add_library(${name}_objects OBJECT ${mup_UNPARSED_ARGUMENTS})
    set_target_properties(${name}_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(${name} MODULE)
    target_link_libraries(${name} PRIVATE ${name}_objects ${_core} minimal_plugin_abi_tag)
    # The warnings, never the MINIMAL_WERROR gate: a user plugin is not
    # minimal's code, and minimal's CI setting must not fail its build.
    _minimal_user_warning_flags(_warning_flags)
    target_compile_options(${name} PRIVATE ${_warning_flags})
    set_target_properties(${name} PROPERTIES PREFIX "" OUTPUT_NAME "${name}")
    cmake_language(EVAL CODE
        "cmake_language(DEFER CALL _minimal_user_plugin_settings [[${name}]])")

    # Deployed files live in the CONFIG DIR, so neither the bundled plugins'
    # relative @loader_path hop nor the staged build-tree layout applies.
    # Absolute install libdir covers the installed harness; BUILD_RPATH covers
    # running the build-tree server. In practice the host has the core already
    # loaded at dlopen time (it links it too), so these are fallbacks.
    set_target_properties(${name} PROPERTIES
        BUILD_RPATH "${CMAKE_BINARY_DIR}/src/server;${CMAKE_BINARY_DIR}/src/client"
        INSTALL_RPATH "${CMAKE_INSTALL_FULL_LIBDIR}")

    if(mup_DEPLOY_DIR)
        set(_deploy_dir "${mup_DEPLOY_DIR}")
    else()
        if(NOT MINIMAL_USER_PLUGIN_DEPLOY_DIR)
            message(FATAL_ERROR
                "minimal_add_user_plugin(${name}): cannot resolve the config dir for "
                "deployment (no MINIMAL_CONFIG_DIR, XDG_CONFIG_HOME, or HOME); "
                "set MINIMAL_USER_PLUGIN_DEPLOY_DIR explicitly")
        endif()
        set(_deploy_dir "${MINIMAL_USER_PLUGIN_DEPLOY_DIR}/${_deploy_subdir}")
    endif()

    add_custom_command(TARGET ${name} POST_BUILD
        COMMAND "${CMAKE_COMMAND}"
                "-DSOURCE_FILE=$<TARGET_FILE:${name}>"
                "-DDEPLOY_DIR=${_deploy_dir}"
                -P "${MINIMAL_DEPLOY_SCRIPT}"
        VERBATIM
        COMMENT "Deploying ${name} -> ${_deploy_dir}")
    message(STATUS "minimal: user plugin '${name}' deploys to ${_deploy_dir}")
endfunction()

# minimal_add_user_plugin_test(<name> <test sources>...)
#
# A test binary for the user plugin <name> (registered by
# minimal_add_user_plugin in the same CMakeLists): <name>-tests, the plugin's
# objects plus <test sources>, linked with Catch2's own main and the test SDK
# for the plugin's kind (minimal::plugin_test_support or
# minimal::client_plugin_test_support, tests/CMakeLists.txt; the headers are
# listed in scripts/test_sdk_headers.txt). EXCLUDE_FROM_ALL like the harness's
# own test binaries: minimal_test_binaries builds it, so `make test` builds and
# runs it, under the ctest label user-plugin. Not deployed. A build without
# the test suite (MINIMAL_BUILD_TESTS=OFF, the server-only preset) has no
# Catch2 and no test SDK, and skips it.
function(minimal_add_user_plugin_test name)
    if(NOT TARGET minimal::plugin_test_support)
        message(STATUS "minimal: user plugin '${name}': tests not built (MINIMAL_BUILD_TESTS=OFF)")
        return()
    endif()
    if(NOT TARGET ${name}_objects)
        message(FATAL_ERROR
            "minimal_add_user_plugin_test(${name}): no user plugin '${name}'; call "
            "minimal_add_user_plugin(${name} ...) first, in the same CMakeLists.txt")
    endif()
    if(NOT ARGN)
        message(FATAL_ERROR "minimal_add_user_plugin_test(${name}): no test sources")
    endif()
    if(MINIMAL_USER_PLUGIN_KIND STREQUAL "server")
        set(_support minimal::plugin_test_support)
    elseif(MINIMAL_USER_PLUGIN_KIND STREQUAL "client")
        set(_support minimal::client_plugin_test_support)
    else()
        message(FATAL_ERROR
            "minimal_add_user_plugin_test(${name}): unknown kind '${MINIMAL_USER_PLUGIN_KIND}' "
            "(expected 'server' or 'client')")
    endif()

    add_executable(${name}-tests EXCLUDE_FROM_ALL ${ARGN})
    target_link_libraries(${name}-tests PRIVATE
        ${name}_objects minimal_plugin_abi_tag ${_support} Catch2::Catch2WithMain)
    _minimal_user_warning_flags(_warning_flags)
    target_compile_options(${name}-tests PRIVATE ${_warning_flags})
    catch_discover_tests(${name}-tests
        TEST_PREFIX "${name}: "
        PROPERTIES LABELS user-plugin)
    add_dependencies(minimal_test_binaries ${name}-tests)
    cmake_language(EVAL CODE
        "cmake_language(DEFER CALL _minimal_user_plugin_test_settings [[${name}]])")
endfunction()
