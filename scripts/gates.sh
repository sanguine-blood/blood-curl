#!/usr/bin/env bash
# Runs every check on the library, several at a time, and prints the whole log of each one that fails.
# Needs blood, bandage, clang, shellcheck, openssl and a python3 that can serve TLS 1.3. The logs are in target/gates.
# There are no here-documents in these scripts and no pipe goes to diff, because macOS puts both into /tmp, which can be out of bounds in a sandbox.
set -uo pipefail
cd "$(dirname "$0")/.." || exit
logs=$PWD/target/gates
# What a process on macOS gets by default.
ulimit -n 256
# A verdict from an earlier run knows nothing of an update to the system's libcurl.
export BLOOD_NO_VERDICT_CACHE=1

# Every function called gate_* is a gate. Commands that share a store get in each other's way, so each has one of its own.
gate_check() { blood --db "$logs/check" check; }
# With nothing but advice to give, `blood lint` exits with 0.
gate_lint() { blood --db "$logs/lint" lint curl fetch tls-check 2>&1 | tee "$logs/findings" && grep -qx 'ok: 0 lint findings' "$logs/findings"; }
gate_bandage() { bandage --fail-on warn; }
gate_shellcheck() { shellcheck scripts/*.sh; }
# The package asks for no warnings itself. Its flags go into the build of every program that uses it, and a newer compiler or newer headers would stop that with a warning that nobody has seen yet.
gate_c() { clang -std=c11 -Wall -Wextra -Werror -fsyntax-only c/*.c; }
gate_test() { blood --db "$logs/test" test; }
gate_test_release() { blood --db "$logs/test_release" test --release; }
gate_test_asan() { blood --db "$logs/test_asan" test --asan; }
gate_test_tsan() { blood --db "$logs/test_tsan" test --tsan; }
gate_test_ubsan() { blood --db "$logs/test_ubsan" test --ubsan; }
gate_tls() { scripts/tls-test.sh; }
gate_tls_asan() { scripts/tls-test.sh --asan; }
gate_shortage() { scripts/shortage-test.sh; }
gate_watch() { clang -std=c11 -g -O1 -Wall -Wextra -Werror -fsanitize=thread scripts/watch.c -lcurl -o "$logs/watch.bin" && "$logs/watch.bin"; }

# With the strict defaults the examples talk to public servers only, so this is as far as they get without a network.
gate_example() {
    # libcurl can name the proxy and port, or the destination followed by the proxy address.
    example fetch.main https://127.0.0.1/ 'private address 127.0.0.1 for 127.0.0.1 is not allowed' &&
        https_proxy=http://127.0.0.1:1 no_proxy=intranet.example example fetch.proxied.main https://server.test/ '127.0.0.1 port 1' 'via 127.0.0.1'
}
example() { # MAIN URL WORDS [ALTERNATIVE]: fail with one of the messages on stderr without echoing the URL.
    local said status
    blood --db "$logs/example" build "$1" -o "$logs/$1" || return
    said=$("$logs/$1" "$2" 2>&1 >"$logs/$1.out")
    status=$?
    echo "$said"
    [[ $status == 1 && ! -s "$logs/$1.out" && $said != *"$2"* ]] || return 1
    [[ $said == *"$3"* || ( $# == 4 && $said == *"$4"* ) ]]
}

version() { sed -n 's/^    version: "\(.*\)"$/\1/p' package.blood; }

# Everything that repeats the version in package.blood.
gate_version() {
    local version status=0
    version=$(version) && [[ -n $version ]] || { echo "package.blood: could not read version"; return 1; }
    grep -qF "\"github:sanguine-blood/blood-curl@v$version\"" README.md || { echo "README.md: the install line does not name version $version"; status=1; }
    grep -qxF "priv const USER_AGENT: str = \"blood-curl/$version\"" curl.blood || { echo "curl.blood: USER_AGENT does not name version $version"; status=1; }
    return "$status"
}

# Checks CHANGELOG.md formatting and that package.blood names a version with an entry.
gate_changelog() {
    local version
    version=$(version) && [[ -n $version ]] || { echo "package.blood: could not read version"; return 1; }
    LC_ALL=C awk -v version="$version" '
        function wrong(what) { printf "CHANGELOG.md:%d: %s\n", NR, what; bad = 1 }
        function newer(a, b,  x, y, i) {
            split(a, x, "."); split(b, y, ".")
            for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) return x[i] + 0 > y[i] + 0
            return 0
        }
        # The end of what stands under a heading, or of a section.
        function closed() { if (kind != "" && text && !entries) wrong("what is under \"" kind "\" above is no list"); kind = ""; text = entries = 0 }
        /\r/ { wrong("a carriage return") }
        /^##/ && !/^###/ {
            closed(); name = $2; inside = 1; begins = name != "Unreleased"
            if ($0 !~ /^## (Unreleased|[0-9]+\.[0-9]+\.[0-9]+ - [0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9])$/) wrong("neither \"## Unreleased\" nor \"## <version> - <date>\"")
            else if (seen[name]++) wrong("a second section for " name)
            else if (name != "Unreleased" && newer(name, version)) wrong("a section for " name ", and package.blood names " version)
            if (!headings++ && name != "Unreleased") wrong("the first section is not Unreleased")
            next
        }
        !inside || /^[ \t]*$/ { next }
        begins {
            begins = 0
            if (/^Tested with Blood [0-9]+\.[0-9]+\.[0-9]+\.$/) next
            wrong("the section for " name " does not begin with \"Tested with Blood <release>.\"")
        }
        /^### / {
            closed(); kind = substr($0, 5)
            if (kind !~ /^(Added|Breaking|Changed|Fixed)$/) wrong("the heading is none of Added, Breaking, Changed and Fixed")
            next
        }
        kind == "" { wrong("text above the first heading of a section"); next }
        { text = 1 }
        /^[ \t]*([-*+]|[0-9]+[.)]) / { entries = 1; if (name == version) made = 1 }
        END {
            closed()
            if (!seen[version]) wrong("no section for " version)
            else if (!made) wrong("no entry for " version)
            exit bad
        }' CHANGELOG.md
}

# The code in the README is that of the examples. Only what a member of a workspace has to do differently is not the same: it depends by path and leaves the grants to workspace.blood.
gate_readme() {
    local version status=0
    version=$(version) && [[ -n $version ]] || { echo "package.blood: could not read version"; return 1; }
    block 1 | sed -e "s|\.Git { url: \"[^\"]*@v$version\" }|.Path { path: \"../..\" }|" -e '/^    grants: \[$/,/^    \]$/d' | same examples/fetch/package.blood || status=1
    grants <workspace.blood >"$logs/grants" || status=1
    block 1 | grants | same workspace.blood "$logs/grants" || status=1
    block 2 | same examples/fetch/main.blood || status=1
    block 3 | same examples/fetch/proxied.blood || status=1
    # The table has a row for each setting, which starts with its name and its default.
    # shellcheck disable=SC2016 # those are the backquotes of Markdown
    sed -n 's/^    pub \([a-z_]*\): .* = \(.*\)$/| `\1` | `\2` /p' curl.blood | sed 's/`USER_AGENT`/this library and its version/' >"$logs/settings" || status=1
    # shellcheck disable=SC2016
    grep '^| `' README.md | cut -d '|' -f 1-3 | same curl.blood "$logs/settings" || status=1
    return "$status"
}
same() { cat >"$logs/block" && diff -u --label README.md --label "$1" "$logs/block" "${2:-$1}"; }
block() { awk -v wanted="$1" '/^```$/ { inside = 0 } inside && n == wanted; /^```blood$/ { inside = 1; n++ }' README.md; }
grants() { sed -n '/^    grants: \[$/,/^    \]$/p'; }

gate_sizes() {
    local long
    long=$(find . \( -name .git -o -name .blood -o -name target \) -prune -o -type f \( -name '*.blood' -o -name '*.[ch]' -o -name '*.py' -o -name '*.sh' \) -print0 | xargs -0 wc -l | awk '$1 > 600 && $2 != "total"') || return 1
    [ -z "$long" ] || { printf 'longer than 600 lines:\n%s\n' "$long"; return 1; }
}

run() { # GATE
    local began=$SECONDS verdict=FAIL
    if "gate_$1" >"$logs/$1.log" 2>&1; then
        verdict="ok  "
        echo "$1" >>"$logs/passed"
    fi
    echo "$verdict  $1, $((SECONDS - began)) s"
}

mkdir -p "$logs"
: >"$logs/passed"
blood pkg fetch >"$logs/fetch.log" 2>&1 || { cat "$logs/fetch.log"; exit 1; }
cores=$(getconf _NPROCESSORS_ONLN) || cores=1
gates=$(declare -F | sed -n 's/^declare -f gate_//p') && [[ -n $gates ]] || { echo "gates: could not enumerate gates" >&2; exit 1; }
# Gives each gate a process group, so that none goes on when this script is stopped.
set -m
stop() {
    local group
    for group in $(jobs -p); do kill -- "-$group" 2>/dev/null; done
}
trap stop EXIT
for gate in $gates; do
    # A build keeps about three cores busy.
    while [ "$(jobs -rp | wc -l)" -ge $((cores / 3 + 1)) ]; do sleep 0.2; done
    run "$gate" &
done
wait
# What a gate could not check here.
for gate in $gates; do sed -n "s/^skip  /skip  $gate: /p" "$logs/$gate.log"; done

# One that never got to its verdict has failed too.
status=0
for gate in $gates; do
    grep -qx "$gate" "$logs/passed" && continue
    status=1
    printf '\n== %s\n' "$gate"
    cat "$logs/$gate.log"
done
[ "$status" -eq 0 ]
