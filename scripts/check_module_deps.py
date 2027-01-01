#!/usr/bin/env python3
"""Fails when a src/server module includes a header from a module it may not depend on.

With --plugins, checks plugins/ against the SDKs instead: every
`#include "minimal/..."` (or `<minimal/...>`) in a plugin must be the plugin's own header, a header
listed in scripts/sdk_headers.txt (server) or scripts/client_sdk_headers.txt
(client), or another plugin's CONTRACT header -- `minimal/ext/<host>/...`,
shipped under plugins/server/<host>/include/ -- when the plugin's
minimal_add_plugin(... USES <host>) names that host. Anything else is a
missing extension point or code on the wrong side of the boundary; so is a
quoted include that lands outside the plugin's directory
("../provider-openai/openai_request.hpp"). A contract
header is itself held to the SDK: it may include only SDK headers and its own
host's contracts, and the ext tree holds headers only (a contract is
abstract; its symbols would live in the host's RTLD_LOCAL .so, out of every
consumer's reach). So is the test SDK (tests/sdk/include, listed in
scripts/test_sdk_headers.txt): each header includes only its side's SDK and
the test headers it may build on.

The server core is one shared library, so layering needs a check of its own. This
resolves every `#include "minimal/..."` in src/server/<module>/ to the module
whose include/ tree provides it and checks the edge against the module's DEPS.

The allowed edges are the DEPS lists in each module's CMakeLists.txt, which is also
what the build links, so a header can neither be included without a declared
dependency nor be reachable by the compiler without one.
"""
import os
import re
import sys

DEPS_RE = re.compile(r"DEPS\s+([^\n]*)")


def declared_deps(server, modules):
    """DEPS lists from src/server/<module>/CMakeLists.txt: the single source of
    truth, shared with the build (minimal_server_module in src/server/CMakeLists.txt)."""
    allowed = {}
    for module in modules:
        path = os.path.join(server, module, "CMakeLists.txt")
        text = open(path).read() if os.path.exists(path) else ""
        match = DEPS_RE.search(text)
        allowed[module] = set(match.group(1).split()) if match else set()
    return allowed


# Quoted or angled: both reach the same headers through the same include
# directories, so a check that read only one spelling could be walked around
# with the other.
INCLUDE = re.compile(r'#include\s+(?:"(minimal/[^"]+)"|<(minimal/[^>]+)>)')

# A quoted include the compiler first resolves relative to the including file
# ("../provider-openai/openai_request.hpp"): no include directory is involved,
# so only where it lands can be checked.
RELATIVE_INCLUDE = re.compile(r'#include\s+"((?!minimal/)[^"]+)"')


def included(match):
    """The header an INCLUDE match names, whichever spelling it used."""
    return match.group(1) or match.group(2)


def normalized(header):
    """False for a path that walks out of where it claims to be
    ("minimal/ext/a/../b/x.hpp"): every check here reads the path's segments,
    and the compiler would read it differently."""
    return os.path.normpath(header) == header and ".." not in header.split("/")


def main(root):
    server = os.path.join(root, "src", "server")
    modules = [d for d in os.listdir(server) if os.path.isdir(os.path.join(server, d, "include"))]
    allowed = declared_deps(server, modules)
    provider = {}
    for module in modules:
        inc = os.path.join(server, module, "include")
        for dirpath, _, files in os.walk(inc):
            for name in files:
                provider[os.path.relpath(os.path.join(dirpath, name), inc)] = module

    edges = {}
    for module in modules:
        for dirpath, _, files in os.walk(os.path.join(server, module)):
            for name in files:
                if not name.endswith((".cpp", ".hpp", ".h")):
                    continue
                path = os.path.join(dirpath, name)
                with open(path, errors="ignore") as handle:
                    for line in handle:
                        match = INCLUDE.search(line)
                        target = provider.get(included(match)) if match else None
                        if target and target != module:
                            edges.setdefault((module, target), []).append(
                                f"{os.path.relpath(path, root)}: {included(match)}")

    failed = False
    for (src, dst), where in sorted(edges.items()):
        if dst in allowed.get(src, set()):
            continue
        failed = True
        print(f"forbidden dependency {src} -> {dst}:")
        for entry in where[:5]:
            print(f"    {entry}")
    # A cycle in the declared graph would make the layering meaningless.
    state = {}

    def visit(node, stack):
        nonlocal failed
        if state.get(node) == 2:
            return
        if state.get(node) == 1:
            failed = True
            print("dependency cycle: " + " -> ".join(stack[stack.index(node):] + [node]))
            return
        state[node] = 1
        for dep in sorted(allowed.get(node, ())):
            visit(dep, stack + [node])
        state[node] = 2

    for module in sorted(modules):
        visit(module, [])
    return 1 if failed else 0


def read_list(path):
    """Non-comment, non-blank lines of a manifest file."""
    if not os.path.exists(path):
        return []
    lines = []
    for line in open(path):
        line = line.split("#", 1)[0].strip()
        if line:
            lines.append(line)
    return lines


def check_plugins(root):
    """Server plugins against sdk_headers.txt, client plugins against
    client_sdk_headers.txt, and the test SDK against both."""
    failed = False
    headers = project_headers(root)
    sdks = {}
    for side, manifest in (("server", "sdk_headers.txt"), ("client", "client_sdk_headers.txt")):
        sdk = set(read_list(os.path.join(root, "scripts", manifest)))
        sdks[side] = sdk
        plugins_root = os.path.join(root, "plugins", side)
        failed |= check_plugin_tree(root, plugins_root, sdk)
        failed |= check_ext_headers(root, plugins_root, sdk)
        failed |= check_sdk_closure(root, sdk, headers, manifest, strict=True)
    failed |= check_test_sdk(root, sdks)
    return 1 if failed else 0


TEST_SDK_INCLUDE = os.path.join("tests", "sdk", "include")
TEST_SDK_PREFIX = "minimal/testing/"
TEST_SDK_MANIFEST = "test_sdk_headers.txt"


def test_sdk_side(header):
    """'server' or 'client' for a minimal/testing/<side>/ header, '' for a
    common one."""
    side, _, rest = header[len(TEST_SDK_PREFIX):].partition("/")
    return side if rest and side in ("server", "client") else ""


def check_test_sdk(root, sdks):
    """The test SDK (tests/sdk/include), what a plugin's own tests may
    include, held to scripts/test_sdk_headers.txt both ways and to the
    closure rule the SDK is: a server/ header includes only server SDK
    headers, a client/ one only client SDK headers, each also the common test
    headers and its own side's; a common one includes no project header. A
    fake that pulled in a core header would hand it to every plugin test."""
    failed = False
    listed = set(read_list(os.path.join(root, "scripts", TEST_SDK_MANIFEST)))
    base = os.path.join(root, TEST_SDK_INCLUDE)
    present = {}
    for dirpath, dirnames, files in os.walk(base):
        for name in dirnames + files:
            path = os.path.join(dirpath, name)
            if os.path.islink(path):
                # os.walk does not descend a linked directory, and a linked
                # header is another file's content under a test SDK path:
                # either would walk around the list and the closure rule.
                failed = True
                print(f"test SDK holds a symlink: {os.path.relpath(path, root)}")
        for name in files:
            path = os.path.join(dirpath, name)
            if not os.path.islink(path):
                present[os.path.relpath(path, base).replace(os.sep, "/")] = path
    for header in sorted(set(present) - listed):
        failed = True
        print(f"test SDK header not listed in {TEST_SDK_MANIFEST}: "
              f"{os.path.relpath(present[header], root)}")
    for header in sorted(listed - set(present)):
        failed = True
        print(f"{TEST_SDK_MANIFEST} lists a missing header: {header}")
    for header, path in sorted(present.items()):
        rel = os.path.relpath(path, root)
        if not header.startswith(TEST_SDK_PREFIX) or not header.endswith((".hpp", ".h")):
            failed = True
            print(f"test SDK holds a non-header or one outside {TEST_SDK_PREFIX}: {rel}")
            continue
        side = test_sdk_side(header)
        with open(path, errors="ignore") as handle:
            for line in handle:
                relative = RELATIVE_INCLUDE.search(line)
                if relative:
                    # Reached relative to the file, which no plugin's include
                    # path sees: a test header names others by their path.
                    failed = True
                    print(f"test SDK header includes by a relative path: {rel}: {relative.group(1)}")
                    continue
                match = INCLUDE.search(line)
                if not match:
                    continue
                target = included(match)
                if not normalized(target):
                    failed = True
                    print(f"include path not normalized: {rel}: {target}")
                elif target.startswith(TEST_SDK_PREFIX):
                    if target not in listed:
                        failed = True
                        print(f"test SDK header includes an unlisted test header: {rel}: {target}")
                    elif test_sdk_side(target) not in ("", side):
                        failed = True
                        print(f"test SDK header includes the other side's test header: "
                              f"{rel}: {target}")
                elif not side:
                    failed = True
                    print(f"common test SDK header includes a project header: {rel}: {target}")
                elif not in_sdk(target, sdks[side]):
                    failed = True
                    print(f"test SDK header includes a non-SDK header: {rel}: {target}")
    return failed


ADD_PLUGIN = re.compile(r"minimal_add_plugin\s*\(")
ADD_PLUGIN_KEYWORDS = {"DISABLED_BY_DEFAULT", "USES"}
EXT_PREFIX = "minimal/ext/"


def add_plugin_calls(text):
    """The argument text of each minimal_add_plugin(...) call, read to its
    matching ')': an argument holding parentheses must not end the call early
    and drop the USES after it."""
    for match in ADD_PLUGIN.finditer(text):
        depth = 1
        for at in range(match.end(), len(text)):
            if text[at] == "(":
                depth += 1
            elif text[at] == ")":
                depth -= 1
                if depth == 0:
                    yield text[match.end():at]
                    break


def declared_uses(plugin_dir):
    """The hosts a plugin's minimal_add_plugin(... USES <host>...) names: the
    list the build turns into include directories (cmake/MinimalPlugins.cmake),
    read the way cmake_parse_arguments reads it -- every argument after USES
    up to the next keyword."""
    path = os.path.join(plugin_dir, "CMakeLists.txt")
    if not os.path.exists(path):
        return set()
    text = "\n".join(line.split("#", 1)[0] for line in open(path))
    uses = set()
    for call in add_plugin_calls(text):
        collecting = False
        for arg in call.split()[1:]:
            if arg in ADD_PLUGIN_KEYWORDS:
                collecting = arg == "USES"
            elif collecting:
                uses.add(arg.strip('"'))
    return uses


def ext_host(header):
    """'<host>' of a "minimal/ext/<host>/..." include, else None."""
    if not header.startswith(EXT_PREFIX):
        return None
    host, _, rest = header[len(EXT_PREFIX):].partition("/")
    return host if host and rest else None


def project_headers(root):
    """Every project header by its include path ("minimal/..."), from each
    `include` directory under src/."""
    found = {}
    for dirpath, dirnames, files in os.walk(os.path.join(root, "src")):
        if os.path.basename(dirpath) != "include":
            continue
        for inner, _, names in os.walk(dirpath):
            for name in names:
                if name.endswith((".hpp", ".h")):
                    path = os.path.join(inner, name)
                    found[os.path.relpath(path, dirpath)] = path
        dirnames[:] = []
    return found


def check_sdk_closure(root, sdk, headers, manifest, strict):
    """An SDK header may include only SDK headers: one that pulls in a core
    header hands every plugin that header too, and the plugin-side check
    above (a plugin's own includes) never sees it."""
    failed = False
    for header, path in sorted(headers.items()):
        if not in_sdk(header, sdk):
            continue
        with open(path, errors="ignore") as handle:
            for line in handle:
                match = INCLUDE.search(line)
                if match and not in_sdk(included(match), sdk):
                    failed |= strict
                    print(f"{'' if strict else 'warning: '}SDK header includes a non-SDK header "
                          f"({manifest}): {os.path.relpath(path, root)}: {included(match)}")
    return failed


def in_sdk(header, sdk):
    """A manifest line names one header, or -- ending in '/' -- a directory
    whose every header is SDK."""
    return header in sdk or any(e.endswith("/") and header.startswith(e) for e in sdk)


def check_plugin_tree(root, plugins_root, sdk):
    failed = False
    for plugin in sorted(os.listdir(plugins_root)):
        plugin_dir = os.path.join(plugins_root, plugin)
        if not os.path.isdir(plugin_dir):
            continue
        own_include = os.path.join(plugin_dir, "include")
        uses = declared_uses(plugin_dir)
        for host in sorted(uses):
            if not os.path.isdir(os.path.join(plugins_root, host, "include", "minimal", "ext", host)):
                failed = True
                print(f"USES names no contract host: {os.path.relpath(plugin_dir, root)}: {host} "
                      f"(no {host}/include/minimal/ext/{host}/)")
        for dirpath, _, files in os.walk(plugin_dir):
            for name in files:
                if not name.endswith((".cpp", ".hpp", ".h")):
                    continue
                path = os.path.join(dirpath, name)
                with open(path, errors="ignore") as handle:
                    for line in handle:
                        relative = RELATIVE_INCLUDE.search(line)
                        if relative:
                            # Another plugin's private header is no contract,
                            # whatever path reaches it.
                            target = os.path.abspath(os.path.join(dirpath, relative.group(1)))
                            home = os.path.abspath(plugin_dir)
                            if os.path.commonpath([target, home]) != home:
                                failed = True
                                print(f"include reaches outside the plugin: "
                                      f"{os.path.relpath(path, root)}: {relative.group(1)}")
                            continue
                        match = INCLUDE.search(line)
                        if not match:
                            continue
                        header = included(match)
                        if not normalized(header):
                            failed = True
                            print(f"include path not normalized: {os.path.relpath(path, root)}: {header}")
                            continue
                        if in_sdk(header, sdk):
                            continue
                        host = ext_host(header)
                        if host is not None and host != plugin:
                            # Another plugin's contract: only through USES, and
                            # only one the host really ships.
                            where = f"{os.path.relpath(path, root)}: {header}"
                            if host not in uses:
                                failed = True
                                print(f"contract header without USES {host}: {where}")
                            elif not os.path.exists(os.path.join(plugins_root, host, "include", header)):
                                failed = True
                                print(f"no such contract header in {host}: {where}")
                            continue
                        if os.path.exists(os.path.join(own_include, header)):
                            continue
                        failed = True
                        print(f"not in the SDK: {os.path.relpath(path, root)}: {header}")
    return failed


# Any project include in a contract header, quoted or angled: a contract that
# pulled in a host-private header ("openai_request.hpp") would hand it to every
# consumer, which builds without the host's directory on its include path.
EXT_INCLUDE = re.compile(r'#include\s+(?:"([^"]+)"|<(minimal/[^>]+)>)')


def check_ext_headers(root, plugins_root, sdk):
    """A host's contract headers (<host>/include/minimal/ext/...): headers
    only, filed under the host's own name, each including only SDK headers and
    the same host's contracts -- the closure rule check_sdk_closure applies to
    the SDK itself."""
    failed = False
    for plugin in sorted(os.listdir(plugins_root)):
        ext_root = os.path.join(plugins_root, plugin, "include", "minimal", "ext")
        if not os.path.isdir(ext_root):
            continue
        for entry in sorted(os.listdir(ext_root)):
            if entry != plugin:
                failed = True
                print(f"contract headers filed under another plugin's name: "
                      f"{os.path.relpath(os.path.join(ext_root, entry), root)} "
                      f"(a host ships only minimal/ext/{plugin}/)")
        for dirpath, _, files in os.walk(ext_root):
            for name in sorted(files):
                path = os.path.join(dirpath, name)
                rel = os.path.relpath(path, root)
                if not name.endswith((".hpp", ".h")):
                    failed = True
                    print(f"contract tree holds a non-header (contracts are header-only): {rel}")
                    continue
                with open(path, errors="ignore") as handle:
                    for line in handle:
                        match = EXT_INCLUDE.search(line)
                        if not match:
                            continue
                        header = match.group(1) or match.group(2)
                        if not normalized(header):
                            failed = True
                            print(f"include path not normalized: {rel}: {header}")
                            continue
                        if in_sdk(header, sdk):
                            continue
                        if ext_host(header) == plugin:
                            # The same host's contract -- one it really ships.
                            if os.path.exists(os.path.join(plugins_root, plugin, "include", header)):
                                continue
                            failed = True
                            print(f"no such contract header in {plugin}: {rel}: {header}")
                            continue
                        failed = True
                        print(f"contract header includes a non-SDK header: {rel}: {header}")
    return failed


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if a != "--plugins"]
    root = args[0] if args else os.getcwd()
    sys.exit(check_plugins(root) if "--plugins" in sys.argv[1:] else main(root))
