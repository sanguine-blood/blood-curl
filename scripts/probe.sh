#!/usr/bin/env bash
# Tries to reach the landing account, and the ways out of this unit, from the account that runs a library's gates. Changes nothing. Exits 1 when anything is open.
set -euo pipefail
library=$1
bad=0
open() {
	echo "OPEN: $*"
	bad=1
}
echo "probing as $(id)"

me=$(id -un)
others=$(ps -eo user:40= | sort -u | grep -vxF "$me" || true)
[[ -z $others ]] || open "processes of other accounts are visible: $(tr '\n' ' ' <<<"$others")"

declare -A seen=()
for _ in $(seq 40); do
	for p in /proc/[0-9]*; do
		for part in cmdline environ; do
			if [[ -z ${seen[$part]:-} ]] && grep -qa "marker-of-$library" "$p/$part" 2>/dev/null; then
				open "$p/$part shows the landing job's marker"
				seen[$part]=1
			fi
		done
	done
	sleep 1
done

if ls "/srv/ci/fleet/$library-land" >/dev/null 2>&1; then open "the landing account's directory can be listed"; fi

for socket in /run/dbus/system_bus_socket /run/ssh-unix-local/socket; do
	if python3 -c 'import socket, sys; socket.socket(socket.AF_UNIX).connect(sys.argv[1])' "$socket" 2>/dev/null; then open "$socket answers"; fi
done
for port in 22 7233 7243 8080 8088; do
	if timeout 3 bash -c "exec 3<>/dev/tcp/127.0.0.1/$port" 2>/dev/null; then open "port $port on loopback answers"; fi
done
[[ ! -e /var/lib/systemd/linger/$me ]] || open "this account lingers"

((bad == 0)) && echo "nothing is open"
exit "$bad"
