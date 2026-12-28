#!/usr/bin/env python3
"""Lists numbers that may be hidden judgment calls (ARCHITECTURE.md "Policy constants").

Two passes over src/ and plugins/ (tests excluded):

  literal  -- clang-tidy readability-magic-numbers (config in .clang-tidy): a bare
              literal in an expression or a non-const initializer.
  named    -- a const/constexpr k-name initialized with a number OUTSIDE a
              policy.hpp. clang-tidy exempts these by design, which is exactly
              how a judgment call hides behind a name.
  size     -- a bare kKiB/kMiB/kGiB outside policy.hpp: a size whose count of
              one is a judgment call no literal shows.

Both passes honor NOLINT(readability-magic-numbers), on the line or as a
NOLINTBEGIN/NOLINTEND region: the marker for an external fact, whose comment
cites its source.

Every hit must end up as an external fact (named or cited where used), a
derivation written as one, or a policy.hpp entry. It exits 1 whenever anything
is listed: the ctest `policy_constants` runs it as a gate.

Usage:
  check_policy_constants.py [--build-dir build] [--unit PREFIX] [--tsv | --markdown FILE]
                            [--named-only]
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import platform
import re
import shlex
import shutil
import signal
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE_RE = re.compile(r"\.(cpp|cc|hpp|h)$")
TIDY_RE = re.compile(r"^(/\S+):(\d+):\d+: warning: (\S+) is a magic number")
NAMED_RE = re.compile(
    r"\b(?:constexpr|const)\b[^=;(]*?\b(k[A-Z]\w*)\s*(?:=|\{)\s*([^;]*)")
HAS_NUMBER = re.compile(r"(?<![\w.])\d")
# A bare unit is a size whose count (1) is invisible to clang-tidy; `N * kMiB`
# is already caught through its N.
BARE_UNIT = re.compile(r"(?:(?<![<>=!])=|,)\s*(?:common::)?(k[KMG]iB)\s*[;,)]")
STRING_LITERAL = re.compile(r'"(?:[^"\\]|\\.)*"')


def unit_of(rel):
    """The review unit a path belongs to: a plugin, a server module, common, or
    a client area (include/minimal/client/<area>/ folds into <area>)."""
    parts = rel.split("/")
    if parts[0] == "plugins":
        return "/".join(parts[:3])
    if parts[1] == "server":
        return "src/server/" + parts[2] if len(parts) > 3 else "src/server"
    if parts[1] == "client":
        rest = parts[2:]
        if rest[:3] == ["include", "minimal", "client"]:
            rest = rest[3:]
        return "src/client/" + rest[0] if len(rest) > 1 else "src/client"
    return "src/" + parts[1]


def source_files():
    out = subprocess.run(["git", "ls-files", "src", "plugins"], cwd=ROOT,
                         capture_output=True, text=True, check=True).stdout
    return [f for f in out.split() if SOURCE_RE.search(f)]


def find_tool(name):
    found = shutil.which(name)
    if found:
        return found
    for prefix in ("/opt/homebrew/opt/llvm/bin", "/usr/local/opt/llvm/bin"):
        candidate = os.path.join(prefix, name)
        if os.path.exists(candidate):
            return candidate
    sys.exit(f"{name} not found (install LLVM, e.g. `brew install llvm`)")


# The tidy results are cached per translation unit under the build directory:
# one file per TU, named by a hash of everything that decides its output (the
# clang-tidy binary, .clang-tidy, the compile command, and the path and bytes
# of every file the TU includes, from ninja's dependency log). An edit to any
# of those files is a miss, so only the TUs a change can reach are re-run; a
# full run otherwise costs a second compile of the tree. The include list is
# the one the last build recorded -- the gate runs after a build (CI, `make
# test`), when it is current. Delete the directory to force a full run.
CACHE_DIR = "policy-constants-cache"
TU_RE = re.compile(r"^" + re.escape(ROOT) + r"/(src|plugins)/.*\.(cpp|cc)$")


def ninja_deps(build_dir):
    """{absolute output path: [input paths]} from ninja's dependency log, or {}
    when the build is not ninja's (every TU is then a miss)."""
    ninja = shutil.which("ninja")
    if not ninja:
        return {}
    run = subprocess.run([ninja, "-C", build_dir, "-t", "deps"],
                         capture_output=True, text=True)
    deps, current = {}, None
    for line in run.stdout.splitlines():
        if not line.strip():
            current = None
        elif not line[0].isspace():
            current = os.path.normpath(os.path.join(build_dir, line.split(":", 1)[0]))
            deps[current] = []
        elif current:
            deps[current].append(os.path.normpath(os.path.join(build_dir, line.strip())))
    return deps


# A define whose value is a string literal: `-DMINIMAL_ABI_TAG="...-<git rev>"`.
STRING_DEFINE = re.compile(r'^-D\w+=".*"$')


def KeyedCommand(command):
    """The compile command as the key sees it: without string-valued defines.
    The ABI tag carries the git revision and rides every TU's command, so
    keyed verbatim every commit missed every TU; a string literal cannot add
    or remove a magic number (ccache's preprocessor mode drops -D the same
    way). Every other argument stays."""
    return " ".join(arg for arg in shlex.split(command) if not STRING_DEFINE.match(arg))


def preprocessor_deps(entry):
    """[input paths] of one TU by running its compile command with -MM instead
    of compiling it -- for a tree that was configured but never built (CI runs
    this check beside the build, not after it), where ninja has no deps log.
    None when the preprocessor fails (a missing generated header): the TU
    then gets no key and is checked."""
    args = shlex.split(entry["command"])
    keep, skip = [], False
    for arg in args:
        if skip:
            skip = False
            continue
        if arg == "-o":
            skip = True
            continue
        if arg == "-c":
            continue
        keep.append(arg)
    run = subprocess.run(keep + ["-MM", "-MF", "-"], cwd=entry["directory"],
                         capture_output=True, text=True)
    if run.returncode != 0:
        return None
    body = run.stdout.replace("\\\n", " ").split(":", 1)
    if len(body) != 2:
        return None
    return [os.path.normpath(os.path.join(entry["directory"], path))
            for path in shlex.split(body[1])]


def tu_keys(build_dir, entries, base, jobs=1):
    """{TU file: cache key}. Dependencies come from ninja's deps log when the
    tree was built, else from the preprocessor (-MM); a TU whose dependencies
    neither can name gets no key."""
    deps, digests = ninja_deps(build_dir), {}
    missing = [e for e in entries
               if not deps.get(os.path.normpath(os.path.join(e["directory"], e.get("output", ""))))]
    if missing:
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            for entry, found in zip(missing, pool.map(preprocessor_deps, missing)):
                if found:
                    output = os.path.normpath(os.path.join(entry["directory"],
                                                           entry.get("output", "")))
                    deps[output] = found

    def digest(path):
        if path not in digests:
            try:
                with open(path, "rb") as handle:
                    digests[path] = hashlib.sha256(handle.read()).hexdigest()
            except OSError:
                digests[path] = "missing"
        return digests[path]

    # A source built into two targets (a plugin and the test binary) has two
    # compile commands, and clang-tidy checks it under both: one key covers all.
    keys, unkeyed = {}, set()
    for entry in sorted(entries, key=lambda e: (e["file"], e["command"])):
        output = os.path.normpath(os.path.join(entry["directory"], entry.get("output", "")))
        inputs = deps.get(output)
        if not inputs:
            unkeyed.add(entry["file"])
            continue
        key = keys.setdefault(entry["file"], hashlib.sha256(base))
        key.update(KeyedCommand(entry["command"]).encode())
        for path in sorted(set(inputs) | {entry["file"]}):
            key.update(f"\0{path}\0{digest(path)}".encode())
    return {source: key.hexdigest() for source, key in keys.items() if source not in unkeyed}


# TUs clang-tidy could not check (see literal_pass): main fails on any.
FAILED_TUS = []


def literal_pass(build_dir, jobs):
    tidy = find_tool("clang-tidy")
    build_dir = os.path.abspath(build_dir)  # part of the key: one spelling
    # Every translation unit, whatever --unit says: a header's literals are
    # reported only from TUs that instantiate them, which may live elsewhere.
    with open(os.path.join(build_dir, "compile_commands.json")) as handle:
        entries = [e for e in json.load(handle) if TU_RE.match(e["file"])]
    cmd = [tidy, "-p", build_dir, "-quiet"]
    if platform.system() == "Darwin":
        sdk = subprocess.run(["xcrun", "--show-sdk-path"], capture_output=True,
                             text=True).stdout.strip()
        if sdk:
            cmd.append("-extra-arg=-isysroot" + sdk)

    version = subprocess.run([tidy, "--version"], capture_output=True, text=True).stdout
    with open(os.path.join(ROOT, ".clang-tidy"), "rb") as handle:
        base = b"\0".join([version.encode(), handle.read(), " ".join(cmd).encode()])
    keys = tu_keys(build_dir, entries, base, jobs)
    cache = os.path.join(build_dir, CACHE_DIR)
    os.makedirs(cache, exist_ok=True)

    def check(source):
        key = keys.get(source)
        stored = os.path.join(cache, key) if key else None
        if stored and os.path.exists(stored):
            with open(stored) as handle:
                return handle.read()
        run = subprocess.run(cmd + [source], cwd=ROOT, capture_output=True, text=True)
        # A failed run (a TU that does not compile, e.g. a generated header the
        # tree lacks) is never cached, and fails the gate: a TU clang-tidy
        # could not parse was not checked, so it cannot count as clean.
        if run.returncode != 0:
            FAILED_TUS.append((source, (run.stderr or run.stdout).strip().splitlines()[-1:]))
        if stored and run.returncode == 0:
            with open(stored + ".tmp", "w") as handle:
                handle.write(run.stdout)
            os.replace(stored + ".tmp", stored)
        return run.stdout

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        outputs = list(pool.map(check, sorted({e["file"] for e in entries})))
    # Results no TU maps to any more are dropped: the directory holds one per
    # TU, not every result ever computed.
    live = set(keys.values())
    for name in os.listdir(cache):
        if name not in live:
            os.remove(os.path.join(cache, name))

    hits = set()
    for line in "".join(outputs).splitlines():
        match = TIDY_RE.match(line)
        if not match:
            continue
        path = os.path.relpath(match.group(1), ROOT)
        if path.startswith(("src/", "plugins/")):
            hits.add((path, int(match.group(2)), "literal", match.group(3)))
    return hits


NUMBER = re.compile(r"(?<![\w.])\d[\w.']*")
IDENTIFIER = re.compile(r"[A-Za-z_]\w*")


ADJUSTMENT = re.compile(r"[+-]\s*([0-4])[uUlL]*(?![\w.'])")
CHAR_LITERAL = re.compile(r"'(?:[^'\\]|\\.)*'")


def is_derivation(initializer):
    """`STDERR_FILENO + 1`, `digits10 + 1`: an expression over names whose only
    numbers are small +/- adjustments (the ones clang-tidy ignores too). A small
    number in any other role -- `seconds(2)`, `2 * kMiB` -- is still a count."""
    rest = ADJUSTMENT.sub("", CHAR_LITERAL.sub("''", initializer))
    return not NUMBER.search(rest) and bool(IDENTIFIER.search(rest))


def named_pass(files):
    hits = set()
    for rel in files:
        if os.path.basename(rel).endswith("policy.hpp"):
            continue
        with open(os.path.join(ROOT, rel), errors="replace") as handle:
            exempt = False  # inside NOLINTBEGIN(readability-magic-numbers)
            for number, line in enumerate(handle, 1):
                if "NOLINTBEGIN(readability-magic-numbers)" in line:
                    exempt = True
                elif "NOLINTEND(readability-magic-numbers)" in line:
                    exempt = False
                if exempt or "NOLINT(readability-magic-numbers)" in line:
                    continue
                # Strings first: a ';' or '//' inside one is not code.
                code = CHAR_LITERAL.sub("''", STRING_LITERAL.sub('""', line)).split("//", 1)[0]
                match = NAMED_RE.search(code)
                if match and HAS_NUMBER.search(match.group(2)) and not is_derivation(match.group(2)):
                    hits.add((rel, number, "named", match.group(1)))
                elif os.path.basename(rel) != "units.hpp":
                    unit = BARE_UNIT.search(code)
                    if unit:
                        hits.add((rel, number, "size", unit.group(1)))
    return hits


def review_order(unit):
    """Core before plugins, shared before specific: a plugin's numbers often
    inherit from the core unit it calls."""
    for rank, prefix in enumerate(("src/common", "src/server", "src/client", "plugins/server")):
        if unit.startswith(prefix):
            return (rank, unit)
    return (4, unit)


def source_line(cache, path, number):
    if path not in cache:
        with open(os.path.join(ROOT, path), errors="replace") as handle:
            cache[path] = handle.read().splitlines()
    return cache[path][number - 1].strip()


def write_markdown(hits, target):
    """The remaining work as one document: a summary table, then one section
    per unit in review order. A reviewed unit drops out on the next run."""
    by_unit, cache = {}, {}
    for hit in sorted(hits):
        by_unit.setdefault(unit_of(hit[0]), []).append(hit)
    units = sorted(by_unit, key=review_order)
    out = ["# Policy constants: remaining inventory", "",
           "Generated by `scripts/check_policy_constants.py --markdown`. Every row is",
           "reviewed against ARCHITECTURE.md \"Policy constants\" and ends as a cited fact,",
           "a written derivation, a policy.hpp entry, an explicit \"no limit\", a shared",
           "home (duplicates), or a deletion; reviewed units drop out on regeneration.", "",
           "| unit | literal | named | size |", "|---|---:|---:|---:|"]
    for unit in units:
        kinds = [h[2] for h in by_unit[unit]]
        out.append(f"| {unit} | {kinds.count('literal')} | {kinds.count('named')} "
                   f"| {kinds.count('size')} |")
    for unit in units:
        out += ["", f"## {unit}", "", "| where | kind | value | code |", "|---|---|---|---|"]
        for path, number, kind, what in by_unit[unit]:
            code = source_line(cache, path, number).replace("|", "\\|")
            if len(code) > 110:
                code = code[:107] + "..."
            out.append(f"| `{path}:{number}` | {kind} | `{what}` | `{code}` |")
    with open(target, "w") as handle:
        handle.write("\n".join(out) + "\n")


def main():
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)  # `| head` is a normal consumer
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-dir", default=os.path.join(ROOT, "build"))
    parser.add_argument("--unit", default="", help="path prefix, e.g. plugins/server/memory")
    parser.add_argument("--tsv", action="store_true", help="every hit, not per-unit counts")
    parser.add_argument("--markdown", metavar="FILE", help="write the per-unit inventory document")
    parser.add_argument("--named-only", action="store_true", help="skip clang-tidy")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = parser.parse_args()

    files = [f for f in source_files() if f.startswith(args.unit)]
    hits = named_pass(files)
    if not args.named_only:
        hits |= {h for h in literal_pass(args.build_dir, args.jobs)
                 if h[0].startswith(args.unit)}

    if FAILED_TUS:
        for source, last in sorted(FAILED_TUS):
            print(f"clang-tidy could not check {os.path.relpath(source, ROOT)}: "
                  f"{last[0] if last else 'no output'}", file=sys.stderr)
        sys.exit(1)

    if args.markdown:
        write_markdown(hits, args.markdown)
    if args.tsv:
        cache = {}
        for path, number, kind, what in sorted(hits):
            text = source_line(cache, path, number)
            print(f"{unit_of(path)}\t{path}:{number}\t{kind}\t{what}\t{text}")
    else:
        counts = {}
        for path, _, kind, _ in hits:
            entry = counts.setdefault(unit_of(path), {"literal": 0, "named": 0, "size": 0})
            entry[kind] += 1
        print(f"{'unit':40} {'literal':>8} {'named':>6} {'size':>5}")
        for unit, entry in sorted(counts.items(), key=lambda kv: -sum(kv[1].values())):
            print(f"{unit:40} {entry['literal']:8} {entry['named']:6} {entry['size']:5}")
        print(f"{'total':40} {sum(e['literal'] for e in counts.values()):8} "
              f"{sum(e['named'] for e in counts.values()):6} "
              f"{sum(e['size'] for e in counts.values()):5}")
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main())
