#!/bin/sh
# scripts/new-plugin.sh's create mode writes the scaffold, test.cpp included,
# with the plugin's name substituted everywhere. The templates themselves are
# built and their tests run through tests/fixtures (scaffold-server,
# scaffold-client); this covers the script's half: which files it writes and
# what it puts in them.
#
# usage: new_plugin_test.sh <repo root> <work dir>

set -eu

repo=$1
work=$2

fail() { printf '%s\n' "new_plugin_test: FAIL: $*" >&2; exit 1; }

rm -rf "$work"
mkdir -p "$work/scripts"
cp "$repo/scripts/new-plugin.sh" "$work/scripts/"
cp -R "$repo/templates" "$work/"

for kind in server client; do
    name="probe-$kind"
    flag=''
    [ "$kind" = client ] && flag=--client
    # shellcheck disable=SC2086  # $flag is empty or one word
    sh "$work/scripts/new-plugin.sh" "$name" $flag > "$work/$kind.out" 2>&1 ||
        fail "$kind: new-plugin.sh exited non-zero: $(cat "$work/$kind.out")"
    dir="$work/user-plugins/$kind/$name"
    for file in "$repo/templates/$kind-plugin"/*; do
        written="$dir/$(basename "$file")"
        [ -f "$written" ] || fail "$kind: $(basename "$file") not written"
        ! grep -q '@PLUGIN_NAME@' "$written" ||
            fail "$kind: $(basename "$file") still holds @PLUGIN_NAME@"
    done
    [ -f "$dir/test.cpp" ] || fail "$kind: no test.cpp"
    grep -q "TEST_CASE(\"$name " "$dir/test.cpp" ||
        fail "$kind: test.cpp does not name the plugin"
    grep -q "minimal_add_user_plugin_test($name test.cpp)" "$dir/CMakeLists.txt" ||
        fail "$kind: CMakeLists.txt does not register the test"
done

# --help prints the header comment and stops there.
sh "$work/scripts/new-plugin.sh" --help > "$work/help.out" ||
    fail "--help exited non-zero"
grep -q '^Either way, next steps:' "$work/help.out" || fail "--help lost the header comment"
grep -q 'make test' "$work/help.out" || fail "--help does not name make test"
! grep -q 'set -eu' "$work/help.out" || fail "--help prints code past the header comment"

rm -rf "$work"
printf '%s\n' "new_plugin_test: ok"
