#!/usr/bin/env bash
# Puts the Blood release that the library pins, checked against scripts/blood-toolchain.sha256, and bandage on a Linux CI runner, under the runner account's home. Running it again costs nothing.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

# The daily job moves this pin, so a newer copy of this script has to keep the library's own.
readonly bandage_commit=b944b856028ffc61e453ea57661f4148f48813db
# Blood wants the pin in the root's workspace.blood when there is one, and in package.blood only when there is none.
manifest=package.blood
[[ ! -e workspace.blood ]] || manifest=workspace.blood
version=$(sed -n 's/^ *toolchain: "\([0-9.]*\)".*/\1/p' "$manifest")
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "ci-setup: $manifest pins no toolchain" >&2; exit 1; }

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
	curl -fsSL --retry 3 -o "$work/$archive" "https://github.com/anomalyco/blood/releases/download/v$version/$archive"
	want=$(awk -v file="$archive" '$2 == file || $2 == "*" file { print $1 }' scripts/blood-toolchain.sha256)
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

# bandage is built from a commit, because the daily job moves the pin to the newest one of its main branch. The binary's name carries the commit, so a new pin builds a new one.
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

# Every upgrade would otherwise leave an old toolchain or an old bandage behind.
for old in "$HOME"/.blood/toolchains/v* "$bin"/bandage-*; do
	case $old in
	"$home" | "$bin/bandage-$bandage_commit") ;;
	*) rm -rf -- "$old" ;;
	esac
done

# The runner's own PATH has no /usr/sbin, where Ubuntu keeps nghttpd.
[[ -z ${GITHUB_PATH:-} ]] || printf '%s\n' /usr/sbin "$bin" >>"$GITHUB_PATH"
blood --version
clang --version | sed -n 1p
