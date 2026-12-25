#!/usr/bin/env bash
# Puts a commit whose gates have passed on main, releases it, and deletes its maintain/ branch. main only ever moves forward, and nothing is forced. For a commit that somebody pushed to main itself, only the release is left. Running it again finishes what stopped halfway.
#   land.sh <commit> <branch>
# Runs in a clone of the library, with what release.sh needs.
set -euo pipefail

commit=$1
branch=$2
refuse() {
	echo "land: $1" >&2
	exit 1
}

[[ $branch == main || $branch == maintain/* ]] || refuse "$branch is not a maintain/ branch"
git fetch --quiet --no-tags origin +refs/heads/main:refs/remotes/origin/main "$commit"

# The gates have passed, so what an earlier run of them reported no longer holds.
reported=$(git ls-remote origin "refs/ci-failures/$commit")
if [[ -n $reported ]]; then
	git push --quiet origin ":refs/ci-failures/$commit"
fi

if [[ $branch != main ]] && ! git merge-base --is-ancestor "$commit" origin/main; then
	git merge-base --is-ancestor origin/main "$commit" || refuse "main has work that $branch lacks"
	# The daily job withdraws a branch by deleting it, and a newer commit on the branch has gates of its own to pass.
	tip=$(git ls-remote origin "refs/heads/$branch")
	[[ $tip == "$commit"* ]] || refuse "$branch no longer ends at $commit"
	git push --quiet origin "$commit:refs/heads/main"
	echo "land: main is now $commit"
fi
"$(dirname "${BASH_SOURCE[0]}")/release.sh" "$commit"

tip=$(git ls-remote origin "refs/heads/$branch")
if [[ $branch != main && $tip == "$commit"* ]]; then
	git push --quiet origin ":refs/heads/$branch"
fi
