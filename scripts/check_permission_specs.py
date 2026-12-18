#!/usr/bin/env python3
"""Every tool's permission defaults live in ONE known place: its plugin's permission.hpp.

What a plugin's tools may do by default, and what an operator or a preset can
set over it, must never be a hunt (docs/PLUGINS.md, "Permissions"). Checked for
every bundled server plugin that registers tools:

  file     -- plugins/server/<plugin>/permission.hpp exists, and the plugin
              defines minimal_plugin_register_permission_models (where its spec
              or model is registered).
  literal  -- a permission mode value (PermissionMode::AlwaysAllow / Ask /
              AlwaysDeny) appears in the plugin's code only in permission.hpp.
              Exempt: a comparison (`== PermissionMode::Ask`), and the files
              that implement a PermissionModel -- turning a slice into an
              answer is what they are for; their defaults still come from
              permission.hpp.
  readme   -- the plugin's README.md has a "## Permissions" section naming
              every tool its spec declares.

Core's own tool (spawn_subagent) has its spec in
src/server/agent/include/minimal/agent/permission.hpp.

Exits 1 when anything is listed: the ctest `permission_specs` runs it as a gate.

Usage: check_permission_specs.py [ROOT]
"""
import os
import re
import sys

MODE_LITERAL = re.compile(r"PermissionMode::(AlwaysAllow|Ask|AlwaysDeny)\b")
COMPARISON = re.compile(r"[=!]=\s*(?:[\w:]*::)?PermissionMode::\w+")
MODEL_CLASS = re.compile(r":\s*public\s+(?:minimal::)?(?:tools::)?PermissionModel\b")
REGISTERS_TOOLS = re.compile(r"\bvoid\s+minimal_plugin_register_tools\s*\(")
REGISTERS_PERMISSIONS = re.compile(r"\bvoid\s+minimal_plugin_register_permission_models\s*\(")
# A spec entry's tool name: the first string of a {"name", PermissionMode...} row.
SPEC_TOOL = re.compile(r'\{\s*"([a-z0-9_]+)"\s*,\s*(?:tools::)?PermissionMode::')
SOURCE = re.compile(r"\.(cpp|hpp|h)$")


def sources(directory):
    for base, _, files in os.walk(directory):
        for name in sorted(files):
            if SOURCE.search(name):
                yield os.path.join(base, name)


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def strip_comments(text):
    """The code with comments blanked out, string and char literals kept --
    a glob like "**/.env" or a URL must not open a comment."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            out.append("\n" * text.count("\n", i, n if j < 0 else j))
            i = n if j < 0 else j + 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def check_plugin(root, plugin_dir, problems):
    rel = os.path.relpath(plugin_dir, root)
    files = list(sources(plugin_dir))
    texts = {path: read(path) for path in files}
    if not any(REGISTERS_TOOLS.search(strip_comments(text)) for text in texts.values()):
        return
    permission = os.path.join(plugin_dir, "permission.hpp")
    if not os.path.isfile(permission):
        problems.append(f"{rel}: registers tools but has no permission.hpp")
    if not any(REGISTERS_PERMISSIONS.search(strip_comments(text)) for text in texts.values()):
        problems.append(f"{rel}: registers tools but no minimal_plugin_register_permission_models")
    for path, text in texts.items():
        if os.path.basename(path) == "permission.hpp":
            continue
        code = strip_comments(text)
        if MODEL_CLASS.search(code):
            continue
        for number, line in enumerate(code.splitlines(), 1):
            if not MODE_LITERAL.search(line):
                continue
            if COMPARISON.search(line) and len(MODE_LITERAL.findall(line)) == len(
                    COMPARISON.findall(line)):
                continue
            problems.append(f"{os.path.relpath(path, root)}:{number}: a permission mode outside "
                            "permission.hpp -- declare the default there")
    readme = os.path.join(plugin_dir, "README.md")
    if not os.path.isfile(readme):
        problems.append(f"{rel}: no README.md with a '## Permissions' section")
        return
    text = read(readme)
    section = re.search(r"^## Permissions\s*$(.*?)(?=^## |\Z)", text, flags=re.M | re.S)
    if section is None:
        problems.append(f"{rel}/README.md: no '## Permissions' section")
        return
    if os.path.isfile(permission):
        for tool in SPEC_TOOL.findall(strip_comments(read(permission))):
            if tool not in section.group(1):
                problems.append(f"{rel}/README.md: '## Permissions' does not name tool '{tool}'")


def main():
    root = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else
                           os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    problems = []
    plugins = os.path.join(root, "plugins", "server")
    for name in sorted(os.listdir(plugins)):
        directory = os.path.join(plugins, name)
        if os.path.isdir(directory):
            check_plugin(root, directory, problems)
    core = os.path.join(root, "src", "server", "agent", "include", "minimal", "agent",
                        "permission.hpp")
    if not os.path.isfile(core):
        problems.append("src/server/agent: spawn_subagent's permission.hpp is missing")
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
