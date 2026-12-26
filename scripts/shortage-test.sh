#!/usr/bin/env bash
# Runs the C shim while each allocation fails in turn, while the system refuses to watch a socket or set FD_CLOEXEC (on macOS), and with few descriptors, under the address and undefined behaviour sanitizers.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$PWD/target/shortage-test
mkdir -p "$work"
clang -std=c11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all scripts/shortage.c -lcurl -o "$work/shortage"

: >"$work/port"
"$work/shortage" serve >"$work/port" &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT
until [ -s "$work/port" ]; do
    kill -0 "$server"
    sleep 0.1
done
port=$(cat "$work/port")

# libcurl 7.80 forgets about a socket when it runs out of memory in this function, in which the shim allocates nothing.
if [ "$("$work/shortage" version)" -lt $((0x075100)) ]; then
    echo 'leak:singlesocket' >"$work/known"
    export LSAN_OPTIONS=suppressions=$work/known
fi

every() { # KIND LEAST: a shortage at each point where the requests need it, and one from there on.
    local outcome needed
    read -r outcome needed < <("$work/shortage" "$port" "$1" 0)
    if [ "$outcome" != worked ] || [ "$needed" -lt "$2" ]; then
        echo "shortage-test: with enough of everything, the requests $outcome and needed $1 $needed times" >&2
        return 1
    fi
    # The number differs a little from run to run.
    for ((n = 1; n <= needed + 5; n++)); do printf '%s %d\n%s %d all\n' "$1" "$n" "$1" "$n"; done
}
every memory 100 >"$work/cases"
every watches 5 >>"$work/cases"
if [ "$(uname -s)" = Darwin ]; then every cloexec 1 >>"$work/cases"; fi
for ((n = 3; n < 24; n++)); do echo "descriptors $n"; done >>"$work/cases"
# shellcheck disable=SC2016 # the inner shell expands them
xargs -P 8 -L 1 bash -c 'out=$("$@" 2>&1) || printf "FAIL: %s\n%s\n" "$*" "$out"' _ "$work/shortage" "$port" <"$work/cases" >"$work/failures"
echo "$(($(wc -l <"$work/cases"))) shortages, $(grep -c '^FAIL: ' "$work/failures" || true) of them handled badly"
cat "$work/failures"
[ ! -s "$work/failures" ]
