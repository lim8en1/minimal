#!/usr/bin/env python3
"""scripts/check_module_deps.py --plugins against fixture trees: the
contract-header rules (minimal/ext/<host>/, USES, the closure rule, headers
only) and the test SDK's (the manifest, each side's closure). The plugin_conformance test runs the checker over the real tree, which
can only show that the tree passes; these show that each violation fails.

usage: check_module_deps_test.py <path to scripts/check_module_deps.py>
"""
import contextlib
import importlib.util
import io
import os
import sys
import tempfile
import unittest

SCRIPT = None  # set from argv in __main__


def load_checker():
    spec = importlib.util.spec_from_file_location("check_module_deps", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Tree:
    """A minimal repo: the two SDK manifests, one SDK header, and whatever
    plugins a test writes."""

    def __init__(self, root):
        self.root = root
        self.write("scripts/sdk_headers.txt", "minimal/plugins/plugin_abi.h\n")
        self.write("scripts/client_sdk_headers.txt", "")
        self.write("src/server/plugins/include/minimal/plugins/plugin_abi.h", "#pragma once\n")
        self.write("src/server/net/include/minimal/net/curl_internal.hpp", "#pragma once\n")
        os.makedirs(os.path.join(root, "plugins", "server"), exist_ok=True)
        os.makedirs(os.path.join(root, "plugins", "client"), exist_ok=True)

    def write(self, rel, text):
        path = os.path.join(self.root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as handle:
            handle.write(text)

    def host(self, contract_text="#pragma once\n#include \"minimal/plugins/plugin_abi.h\"\n"):
        """provider-openai exporting one contract, and using it itself."""
        self.write("plugins/server/provider-openai/CMakeLists.txt",
                   "minimal_add_plugin(provider-openai plugin.cpp)\n")
        self.write("plugins/server/provider-openai/include/minimal/ext/provider-openai/dialect.hpp",
                   contract_text)
        self.write("plugins/server/provider-openai/plugin.cpp",
                   '#include "minimal/ext/provider-openai/dialect.hpp"\n')

    def test_sdk(self, headers, listed=None):
        """Test SDK headers {path under minimal/testing/: text}, listed in
        test_sdk_headers.txt (all of them unless `listed` says which)."""
        for rel, text in headers.items():
            self.write(f"tests/sdk/include/minimal/testing/{rel}", text)
        names = headers.keys() if listed is None else listed
        self.write("scripts/test_sdk_headers.txt",
                   "".join(f"minimal/testing/{rel}\n" for rel in names))

    def consumer(self, cmake_args, include="minimal/ext/provider-openai/dialect.hpp"):
        self.write("plugins/server/openai-vllm/CMakeLists.txt",
                   f"minimal_add_plugin(openai-vllm {cmake_args})\n")
        self.write("plugins/server/openai-vllm/plugin.cpp", f'#include "{include}"\n')


class CheckerTest(unittest.TestCase):
    def setUp(self):
        self.checker = load_checker()
        self.tmp = tempfile.TemporaryDirectory()
        self.tree = Tree(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def run_checker(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = self.checker.check_plugins(self.tree.root)
        return code, out.getvalue()

    def assert_passes(self):
        code, out = self.run_checker()
        self.assertEqual(code, 0, out)

    def assert_fails(self, needle):
        code, out = self.run_checker()
        self.assertEqual(code, 1, out)
        self.assertIn(needle, out)

    def test_a_host_and_a_consumer_that_uses_it_pass(self):
        self.tree.host()
        self.tree.consumer("plugin.cpp USES provider-openai")
        self.assert_passes()

    def test_uses_after_the_disabled_keyword_and_across_lines_is_read(self):
        self.tree.host()
        self.tree.consumer("DISABLED_BY_DEFAULT\n    plugin.cpp  # the glue\n"
                           "    USES provider-openai")
        self.assert_passes()

    def test_a_contract_include_without_uses_fails(self):
        self.tree.host()
        self.tree.consumer("plugin.cpp")
        self.assert_fails("contract header without USES provider-openai")

    def test_uses_of_a_plugin_exporting_no_contracts_fails(self):
        self.tree.host()
        self.tree.write("plugins/server/tools-web/CMakeLists.txt",
                        "minimal_add_plugin(tools-web plugin.cpp)\n")
        self.tree.consumer("plugin.cpp USES tools-web", include="minimal/plugins/plugin_abi.h")
        self.assert_fails("USES names no contract host")

    def test_a_contract_the_host_does_not_ship_fails(self):
        self.tree.host()
        self.tree.consumer("plugin.cpp USES provider-openai",
                           include="minimal/ext/provider-openai/missing.hpp")
        self.assert_fails("no such contract header in provider-openai")

    def test_a_contract_including_a_core_header_fails(self):
        self.tree.host('#pragma once\n#include "minimal/net/curl_internal.hpp"\n')
        self.assert_fails("contract header includes a non-SDK header")

    def test_a_contract_including_a_host_private_header_fails(self):
        self.tree.host('#pragma once\n#include "openai_request.hpp"\n')
        self.assert_fails("contract header includes a non-SDK header")

    def test_a_contract_including_another_hosts_contract_fails(self):
        self.tree.host('#pragma once\n#include <minimal/ext/tools-web/search_backend.hpp>\n')
        self.assert_fails("contract header includes a non-SDK header")

    def test_a_contract_including_its_own_hosts_contracts_and_the_std_library_passes(self):
        self.tree.host('#pragma once\n#include <string>\n#include <nlohmann/json.hpp>\n'
                       '#include "minimal/ext/provider-openai/types.hpp"\n')
        self.tree.write("plugins/server/provider-openai/include/minimal/ext/provider-openai/"
                        "types.hpp", "#pragma once\n")
        self.assert_passes()

    def test_a_source_file_in_the_contract_tree_fails(self):
        self.tree.host()
        self.tree.write("plugins/server/provider-openai/include/minimal/ext/provider-openai/"
                        "dialect.cpp", "int x;\n")
        self.assert_fails("contracts are header-only")

    def test_contracts_filed_under_another_name_fail(self):
        self.tree.host()
        self.tree.write("plugins/server/provider-openai/include/minimal/ext/tools-web/x.hpp",
                        "#pragma once\n")
        self.assert_fails("contract headers filed under another plugin's name")

    def test_an_angled_include_of_a_core_header_fails(self):
        # The build reaches core's headers either way; so must the check.
        self.tree.host()
        self.tree.write("plugins/server/provider-openai/other.cpp",
                        "#include <minimal/net/curl_internal.hpp>\n")
        self.assert_fails("not in the SDK: plugins/server/provider-openai/other.cpp: "
                          "minimal/net/curl_internal.hpp")

    def test_an_angled_contract_include_without_uses_fails(self):
        self.tree.host()
        self.tree.write("plugins/server/openai-vllm/CMakeLists.txt",
                        "minimal_add_plugin(openai-vllm plugin.cpp)\n")
        self.tree.write("plugins/server/openai-vllm/plugin.cpp",
                        "#include <minimal/ext/provider-openai/dialect.hpp>\n")
        self.assert_fails("contract header without USES provider-openai")

    def test_an_include_that_walks_out_of_its_path_fails(self):
        self.tree.host()
        self.tree.consumer("plugin.cpp USES provider-openai",
                           include="minimal/ext/provider-openai/../../net/curl_internal.hpp")
        self.assert_fails("include path not normalized")

    def test_a_relative_include_of_another_plugins_header_fails(self):
        self.tree.host()
        self.tree.consumer("plugin.cpp USES provider-openai",
                           include="../provider-openai/openai_request.hpp")
        self.assert_fails("include reaches outside the plugin: "
                          "plugins/server/openai-vllm/plugin.cpp: "
                          "../provider-openai/openai_request.hpp")

    def test_a_relative_include_within_the_plugin_passes(self):
        self.tree.host()
        self.tree.write("plugins/server/provider-openai/permission.hpp", "#pragma once\n")
        self.tree.write("plugins/server/provider-openai/sub/other.cpp",
                        '#include "../permission.hpp"\n#include "local.hpp"\n')
        self.assert_passes()

    def test_uses_after_an_argument_with_parentheses_is_read(self):
        self.tree.host()
        self.tree.consumer('plugin.cpp "$<$<BOOL:ON>:extra(x)>" USES provider-openai')
        self.assert_passes()

    def test_a_contract_walking_out_of_its_own_host_fails(self):
        self.tree.host('#pragma once\n#include "minimal/ext/provider-openai/../tools-web/x.hpp"\n')
        self.assert_fails("include path not normalized")

    def test_a_contract_naming_a_same_host_contract_it_lacks_fails(self):
        self.tree.host('#pragma once\n#include "minimal/ext/provider-openai/absent.hpp"\n')
        self.assert_fails("no such contract header in provider-openai")

    def test_a_test_sdk_on_its_sides_sdks_and_common_headers_passes(self):
        self.tree.write("scripts/client_sdk_headers.txt", "minimal/client/sdk/\n")
        self.tree.test_sdk({
            "temp_dir.hpp": "#pragma once\n#include <filesystem>\n",
            "server/fake.hpp": '#pragma once\n#include "minimal/plugins/plugin_abi.h"\n'
                               '#include "minimal/testing/temp_dir.hpp"\n',
            "server/more.hpp": '#pragma once\n#include <minimal/testing/server/fake.hpp>\n',
            "client/harness.hpp": '#pragma once\n#include <ftxui/dom/node.hpp>\n'
                                  '#include "minimal/client/sdk/render.hpp"\n',
        })
        self.assert_passes()

    def test_an_unlisted_test_sdk_header_fails(self):
        self.tree.test_sdk({"temp_dir.hpp": "#pragma once\n", "env.hpp": "#pragma once\n"},
                           listed=["temp_dir.hpp"])
        self.assert_fails("test SDK header not listed in test_sdk_headers.txt: "
                          "tests/sdk/include/minimal/testing/env.hpp")

    def test_a_listed_test_sdk_header_that_is_missing_fails(self):
        self.tree.test_sdk({"temp_dir.hpp": "#pragma once\n"},
                           listed=["temp_dir.hpp", "server/gone.hpp"])
        self.assert_fails("test_sdk_headers.txt lists a missing header: "
                          "minimal/testing/server/gone.hpp")

    def test_a_server_test_header_including_a_core_header_fails(self):
        self.tree.test_sdk({"server/fake.hpp":
                            '#pragma once\n#include "minimal/net/curl_internal.hpp"\n'})
        self.assert_fails("test SDK header includes a non-SDK header: "
                          "tests/sdk/include/minimal/testing/server/fake.hpp: "
                          "minimal/net/curl_internal.hpp")

    def test_a_client_test_header_including_a_server_sdk_header_fails(self):
        self.tree.test_sdk({"client/harness.hpp":
                            '#pragma once\n#include "minimal/plugins/plugin_abi.h"\n'})
        self.assert_fails("test SDK header includes a non-SDK header")

    def test_a_test_header_including_the_other_sides_fails(self):
        self.tree.test_sdk({"server/fake.hpp": "#pragma once\n",
                            "client/harness.hpp":
                                '#pragma once\n#include "minimal/testing/server/fake.hpp"\n'})
        self.assert_fails("test SDK header includes the other side's test header")

    def test_a_common_test_header_including_a_project_header_fails(self):
        self.tree.test_sdk({"temp_dir.hpp":
                            '#pragma once\n#include "minimal/plugins/plugin_abi.h"\n'})
        self.assert_fails("common test SDK header includes a project header")

    def test_a_common_test_header_including_a_side_header_fails(self):
        self.tree.test_sdk({"server/fake.hpp": "#pragma once\n",
                            "temp_dir.hpp":
                                '#pragma once\n#include "minimal/testing/server/fake.hpp"\n'})
        self.assert_fails("test SDK header includes the other side's test header")

    def test_a_symlink_in_the_test_sdk_fails(self):
        self.tree.test_sdk({"temp_dir.hpp": "#pragma once\n"})
        os.symlink(os.path.join(self.tree.root, "src", "server", "net", "include", "minimal", "net"),
                   os.path.join(self.tree.root, "tests", "sdk", "include", "minimal", "testing",
                                "server"))
        self.assert_fails("test SDK holds a symlink: tests/sdk/include/minimal/testing/server")

    def test_a_relative_include_in_the_test_sdk_fails(self):
        self.tree.test_sdk({"server/fake.hpp": '#pragma once\n#include "../temp_dir.hpp"\n',
                            "temp_dir.hpp": "#pragma once\n"})
        self.assert_fails("test SDK header includes by a relative path")

    def test_an_angled_core_include_in_a_server_module_is_layered(self):
        self.tree.write("src/server/plugins/CMakeLists.txt", "minimal_server_module(plugins)\n")
        self.tree.write("src/server/net/CMakeLists.txt", "minimal_server_module(net)\n")
        self.tree.write("src/server/plugins/registry.cpp",
                        "#include <minimal/net/curl_internal.hpp>\n")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = self.checker.main(self.tree.root)
        self.assertEqual(code, 1, out.getvalue())
        self.assertIn("forbidden dependency plugins -> net", out.getvalue())


if __name__ == "__main__":
    SCRIPT = sys.argv.pop(1)
    unittest.main()
