#!/usr/bin/env bash
# Puts Blood and bandage on a Linux CI runner, under the runner account's home. Running it again costs nothing.
#
# With no argument it installs the toolchain package.blood pins, checked against scripts/blood-toolchain.sha256.
# With a version, or "latest", it installs that release instead and repins this checkout to it, so CI can show whether a new compiler breaks the library.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

readonly bandage_commit=2ebdeb69a04d80cc66ac1bede258b6f5dc120fa0
releases=https://github.com/anomalyco/blood/releases
pinned=$(sed -n 's/^ *toolchain: "\([0-9.]*\)".*/\1/p' package.blood)
[[ -n $pinned ]] || { echo "ci-setup: package.blood pins no toolchain" >&2; exit 1; }

version=${1:-$pinned}
if [[ $version == latest ]]; then
	version=$(curl -fsSLI --retry 3 -o /dev/null -w '%{url_effective}' "$releases/latest")
	version=${version##*/v}
fi
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "ci-setup: not a Blood version: $version" >&2; exit 1; }

case $(uname -m) in
x86_64) arch=x86_64 ;;
aarch64 | arm64) arch=arm64 ;;
*) echo "ci-setup: no Blood build for $(uname -m)" >&2; exit 1 ;;
esac

home=$HOME/.blood/toolchains/v$version
if [[ ! -x $home/blood ]]; then
	archive=blood-$version-linux-$arch.tar.gz
	work=$(mktemp -d)
	trap 'rm -rf -- "$work"' EXIT
	curl -fsSL --retry 3 -o "$work/$archive" "$releases/download/v$version/$archive"
	if [[ $version == "$pinned" ]]; then
		sums=scripts/blood-toolchain.sha256
	else
		sums=$work/SHA256SUMS.txt
		curl -fsSL --retry 3 -o "$sums" "$releases/download/v$version/SHA256SUMS.txt"
	fi
	want=$(awk -v file="$archive" '$2 == file || $2 == "*" file { print $1 }' "$sums")
	[[ $want =~ ^[0-9a-f]{64}$ ]] || { echo "ci-setup: no checksum for $archive" >&2; exit 1; }
	printf '%s  %s\n' "$want" "$work/$archive" | sha256sum -c --quiet
	mkdir -p "$work/toolchain" "${home%/*}"
	tar -xzf "$work/$archive" -C "$work/toolchain"
	# A rename, so a job killed here cannot leave half a toolchain that looks installed.
	mv -T "$work/toolchain" "$home"
fi
bin=$HOME/.blood/bin
mkdir -p "$bin"
ln -sfn "$home/blood" "$bin/blood"
ln -sfn "$home/blood-dev" "$bin/blood-dev"
export PATH=$bin:$PATH

if [[ $version != "$pinned" ]]; then
	sed -i "s/^\( *toolchain: \)\"$pinned\"/\1\"$version\"/" package.blood
	blood pkg update
fi

# bandage has no releases, so it is built from a pinned commit. The binary's name carries the commit, so a new pin builds a new one.
if [[ ! -x $bin/bandage-$bandage_commit ]]; then
	source=$(mktemp -d)
	trap 'rm -rf -- "${work:-}" "$source"' EXIT
	git -C "$source" init -q
	git -C "$source" fetch -q --depth 1 https://github.com/anveld-dev/bandage.git "$bandage_commit"
	git -C "$source" checkout -q FETCH_HEAD
	(cd "$source" && blood pkg fetch && blood build --release)
	install -m 0755 "$source/bandage" "$bin/bandage-$bandage_commit.new"
	mv -T "$bin/bandage-$bandage_commit.new" "$bin/bandage-$bandage_commit"
fi
ln -sfn "bandage-$bandage_commit" "$bin/bandage"

# The daily run against the newest release would otherwise leave every old toolchain behind.
for old in "$HOME"/.blood/toolchains/v*; do
	[[ $old == "$home" || $old == "$HOME/.blood/toolchains/v$pinned" ]] || rm -rf -- "$old"
done

[[ -z ${GITHUB_PATH:-} ]] || echo "$bin" >>"$GITHUB_PATH"
blood --version
clang --version | head -1
