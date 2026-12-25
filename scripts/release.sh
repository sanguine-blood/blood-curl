#!/usr/bin/env bash
# Releases a commit of main whose package.blood names a version without a tag, once CHANGELOG.md has that version's section: an annotated tag and a GitHub release, both with the section as their text. Otherwise it does nothing. It fails when such a section does not begin with `Tested with Blood <release>.` for the release that the commit pins. Running it again, for this commit or a later one, finishes a release that stopped after its tag.
#   release.sh <commit>
# Runs in a clone of the library, with GITHUB_API_URL, GITHUB_REPOSITORY and GITHUB_TOKEN as a workflow has them.
set -euo pipefail

commit=$1
nothing() {
	echo "release: nothing to do, $1"
	exit 0
}

git merge-base --is-ancestor "$commit" origin/main || nothing "$commit is not on main"

version=$(git show "$commit:package.blood" | awk -F '"' '/^ *version: "/ && !seen++ { print $2 }')
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || nothing "package.blood names no release version"
tag=v$version

changelog=$(git show "$commit:CHANGELOG.md" 2>/dev/null) || nothing "there is no CHANGELOG.md"
section=$(awk -v version="$version" '
	/^## / { inside = index($0 " - ", "## " version " - ") == 1; next }
	inside && (text || NF) { text = 1; print }
' <<<"$changelog")
[[ -n $section ]] || nothing "CHANGELOG.md has no section for $version"

releases=$GITHUB_API_URL/repos/$GITHUB_REPOSITORY/releases
# Prints the status of the answer. The token goes through a pipe because anyone on the machine can read a command line.
github() {
	curl --silent --show-error --max-time 30 --retry 3 --retry-all-errors --output /dev/null --write-out '%{http_code}' \
		--header @<(printf 'Authorization: Bearer %s\n' "$GITHUB_TOKEN") --header 'Accept: application/vnd.github+json' "$@"
}

tagged=$(git ls-remote origin "refs/tags/$tag")
if [[ -z $tagged ]]; then
	# Blood ignores what a fetched package pins, so a user can only go by this line. workspace.blood has the pin if there is one.
	pin=$({ git show "$commit:workspace.blood" 2>/dev/null || git show "$commit:package.blood"; } | awk -F '"' '/^ *toolchain: "/ && !seen++ { print $2 }')
	tested="Tested with Blood $pin."
	if [[ ${section%%$'\n'*} != "$tested" ]]; then
		echo "release: the section for $version does not begin with \"$tested\"" >&2
		exit 1
	fi
	# Git's own cleanup would take the section's headings for comments.
	git tag --annotate --cleanup=whitespace --message "$tag" --message "$section" "$tag" "$commit"
	git push --quiet origin "refs/tags/$tag"
elif [[ $(github "$releases/tags/$tag") == 200 ]]; then
	nothing "$tag is out"
fi

answer=$(jq -n --arg tag "$tag" --arg text "$section" '{tag_name: $tag, name: $tag, body: $text}' | github --data-binary @- "$releases") || answer=none
# GitHub refuses a second release of a tag, so what counts is that there is one: it may be from a try whose answer got lost.
if [[ $answer != 201 && $(github "$releases/tags/$tag") != 200 ]]; then
	echo "release: GitHub answered $answer to the release of $tag" >&2
	exit 1
fi
echo "release: $tag is out"
