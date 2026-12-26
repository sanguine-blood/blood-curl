#!/usr/bin/env bash
# Runs the client against real TLS servers on this machine, with certificates made on the spot, and then looks for secrets in the memory that it frees.
# usage: scripts/tls-test.sh [option of `blood build`, such as --asan]
# OPENSSL and PYTHON name the programs to use, if not the ones in PATH.
set -euo pipefail
cd "$(dirname "$0")/.."
openssl=${OPENSSL:-openssl}
python=${PYTHON:-python3}
# Runs with different options can go side by side.
work=$PWD/target/tls-test$(printf '%s' "$@")

if ! "$python" -I -c 'import ssl, sys; sys.exit(not (ssl.HAS_TLSv1_3 and ssl.HAS_ALPN))'; then
    echo "tls-test: $python cannot serve TLS 1.3. Name another one in PYTHON." >&2
    exit 1
fi
rm -rf "$work/issued" "$work/system" "$work"/*.pem "$work"/*.key "$work"/*.csr "$work/index.txt"* "$work/serial"* "$work/ca.cnf"
mkdir -p "$work/issued" "$work/system"
blood --db "$work/store" build tls_check.main -o "$work/client" "$@"

# `openssl ca` is the one command that sets both dates of a certificate in LibreSSL and in every OpenSSL.
make_certificates() {
    cd "$work"
    : >index.txt
    echo 1000 >serial
    echo '[ca]
default_ca = here
[here]
new_certs_dir = issued
database = index.txt
serial = serial
default_md = sha256
policy = any
unique_subject = no
[any]
commonName = supplied
[req]
distinguished_name = asked
[asked]
[authority]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
[here_too]
basicConstraints = critical,CA:FALSE
subjectAltName = IP:127.0.0.1,DNS:localhost,DNS:good.test
[unnamed]
basicConstraints = critical,CA:FALSE
[elsewhere]
basicConstraints = critical,CA:FALSE
subjectAltName = DNS:elsewhere.test' >ca.cnf
    self_signed trusted authority &&
        self_signed other authority &&
        self_signed self-signed here_too &&
        issued good trusted here_too -1 30 &&
        issued expired trusted here_too -30 -2 &&
        issued not-yet trusted here_too 2 30 &&
        issued elsewhere trusted elsewhere -1 30 &&
        issued stranger other here_too -1 30 &&
        # A name that clears the screen of whoever prints it.
        issued odd trusted unnamed -1 30 "$(printf 'odd\033[2Jname')" &&
        "$openssl" ec -in good.key -aes128 -passout pass:secret -out locked.key || return
    for authority in trusted other; do
        local hash
        hash=$("$openssl" x509 -hash -noout -in "$authority.pem") || return
        cp "$authority.pem" "system/$hash.0" || return
    done
}
new_key() { "$openssl" ecparam -name prime256v1 -genkey -noout -out "$1.key"; }
self_signed() { # NAME EXTENSIONS
    new_key "$1" &&
        "$openssl" req -x509 -new -key "$1.key" -subj "/CN=$1" -days 30 -config ca.cnf -extensions "$2" -out "$1.pem"
}
issued() { # NAME AUTHORITY EXTENSIONS FIRST_DAY LAST_DAY [COMMON_NAME], with days counted from today
    local from to
    from=$(day "$4") && to=$(day "$5") &&
        new_key "$1" &&
        "$openssl" req -new -key "$1.key" -subj "/CN=${6:-$1}" -config ca.cnf -out "$1.csr" &&
        "$openssl" ca -batch -notext -config ca.cnf -cert "$2.pem" -keyfile "$2.key" -extensions "$3" -startdate "$from" -enddate "$to" -in "$1.csr" -out "$1.pem"
}
day() { "$python" -I -c 'import sys, time; print(time.strftime("%Y%m%d%H%M%SZ", time.gmtime(time.time() + 86400 * int(sys.argv[1]))))' "$1"; }

if ! (make_certificates) >"$work/openssl.log" 2>&1; then
    cat "$work/openssl.log" >&2
    exit 1
fi

: >"$work/ports"
# Newer releases of OpenSSL list so many signature algorithms when they ask for a client certificate that Apple's TLS library gives up. Python can only shorten the list since 3.15.
echo 'openssl_conf = all
[all]
ssl_conf = tls
[tls]
system_default = every_context
[every_context]
ClientSignatureAlgorithms = ECDSA+SHA256:RSA-PSS+SHA256' >"$work/server.cnf"
OPENSSL_CONF=$work/server.cnf "$python" -I scripts/tls-check/server.py "$work" >"$work/server.log" 2>&1 &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT
until grep -q '^ready$' "$work/ports"; do
    if ! kill -0 "$server" 2>/dev/null; then
        cat "$work/server.log" >&2
        exit 1
    fi
    sleep 0.1
done

# The client has to go by its configuration alone, so the environment names a proxy that is not there, and keeps the real ones from being used. It also asks Apple's libcurl for a TLS library that stops at TLS 1.2.
export http_proxy=http://127.0.0.1:1 https_proxy=http://127.0.0.1:1 all_proxy=http://127.0.0.1:1 no_proxy=good.test CURL_SSL_BACKEND=secure-transport
client() { "$python" -I scripts/tls-check/terminal.py 120 env "$@"; }
client_with() { # NAME [VARIABLE=VALUE...]: runs the part of the client called NAME, with scripts/tls-check/NAME.c loaded into it.
    local name=$1 variable=LD_PRELOAD kind=(-shared -fPIC)
    shift
    if [ "$(uname)" = Darwin ]; then variable=DYLD_INSERT_LIBRARIES kind=(-dynamiclib -undefined dynamic_lookup); fi
    rm -f "$work/$name.so" &&
        clang -std=c11 -O1 -fno-omit-frame-pointer -Wall -Wextra -Werror "${kind[@]}" "scripts/tls-check/$name.c" -o "$work/$name.so" || return
    client "$@" "$variable=$work/$name.so" "$work/client" "$work" "$name"
}
client_expect() { # MARKER NAME [VARIABLE=VALUE...]: runs client_with and verifies the interposer destructor printed MARKER.
    local marker=$1 out
    shift
    if out=$(client_with "$@"); then
        printf '%s\n' "$out"
        if [[ $out != *"$marker"* ]]; then
            echo "FAIL  $1 destructor did not print expected marker: $marker" >&2
            return 1
        fi
    else
        local rc=$?
        printf '%s\n' "$out"
        return "$rc"
    fi
}
status=0
client "$work/client" "$work" || status=$?
client_with system SYSTEM_CERTS="$work/system" || status=$?
client_with nap || status=$?
client_with old || status=$?
client_expect "ok    lookup.c intercepted getaddrinfo" lookup || status=$?
client_expect "ok    lookup.c blocked QUICK_EXIT" lookup NO_QUICK_EXIT=1 || status=$?
client_with narrow || status=$?
client_with late || status=$?
if [ "$(uname)" = Linux ]; then client_expect "ok    blunt.c intercepted SSL_get_error" blunt || status=$?; fi
# The runtime would otherwise keep freed memory to itself. The sanitizers have a `free` of their own.
if [[ "$*" != *san* ]]; then
    client_expect "ok    no secret in " secrets BLOOD_RT_NOCACHE=1 || status=$?
fi
if [ "$status" -ne 0 ]; then echo "tls-test: failed with status $status. The servers' side is in $work/server.log" >&2; fi
exit "$status"
