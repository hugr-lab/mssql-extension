#!/usr/bin/env bash
# The released versions of the documentation, made from the release tags: for every tag v<X.Y.Z> from 0.3.0 on,
# website/versioned_docs/version-X.Y.Z and its sidebar are the tag's website/docs and website/sidebars.ts, and
# website/versions.json lists them, the newest first. Docusaurus serves that one at the site's root and the live
# docs/ tree as "Next" under /next/. pages.yml and docs-build.yml run this before they build; what it writes is
# not committed. Without it a local build has the current docs alone.
#
# 0.2.3 and 0.2.4 are committed snapshots: links in them were repaired after their tags. No other version before
# 0.3.0 has pages here.
#
#   scripts/ci/docs_versions.sh            # needs the tags (git fetch --tags) and node 22.18 or later
set -euo pipefail

cd "$(git rev-parse --show-toplevel)"
docs=website/versioned_docs
sidebars=website/versioned_sidebars
first=0.3.0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

made=0
while read -r tag; do
	version=${tag#v}
	[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || continue # a pre-release is no version of the docs
	[ "$(printf '%s\n' "$first" "$version" | sort -V | head -1)" = "$first" ] || continue
	mkdir "$tmp/$version"
	git archive --format=tar "$tag" website/docs website/sidebars.ts | tar -x -C "$tmp/$version"
	mkdir -p "$docs" "$sidebars"
	rm -rf "${docs:?}/version-$version"
	mv "$tmp/$version/website/docs" "$docs/version-$version"
	# what `docusaurus docs:version` writes for a sidebar: the module's value as JSON
	node --experimental-strip-types --no-warnings --input-type=module -e '
		const {pathToFileURL} = await import("node:url");
		const sidebar = (await import(pathToFileURL(process.argv[1]))).default;
		console.log(JSON.stringify(sidebar, null, 2));
	' "$tmp/$version/website/sidebars.ts" >"$sidebars/version-$version-sidebars.json"
	echo "docs of $tag: version $version"
	made=$((made + 1))
done < <(git tag --list 'v*')

# v0.3.0 is released, so none found means the tags were not fetched: the site would lose its released docs.
if [ "$made" -eq 0 ]; then
	echo "docs_versions.sh: no release tag from v$first on; fetch the tags first (git fetch --tags)" >&2
	exit 1
fi

find "$docs" -mindepth 1 -maxdepth 1 -type d -name 'version-*' | sed 's|.*/version-||' | sort -rV |
	node -e 'const v = require("node:fs").readFileSync(0, "utf8").trim().split("\n"); console.log(JSON.stringify(v, null, 2))' \
		>website/versions.json
echo "versions: $(tr -d '\n ' <website/versions.json)"
