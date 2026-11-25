#!/bin/sh
set -eu

tag=${name:-}
if ! printf '%s\n' "$tag" | grep -Eq '^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$'; then
    printf '%s\n' 'Usage: make release name=vX.Y.Z' >&2
    exit 1
fi
head=$(git rev-parse HEAD)
remote=$(git ls-remote --exit-code origin refs/heads/main)
if [ "$tag" != "v$(git show HEAD:VERSION)" ] || [ "$head" != "${remote%%[[:space:]]*}" ]; then
    printf '%s\n' 'The tag must match VERSION at HEAD, and HEAD must be pushed to origin/main.' >&2
    exit 1
fi
existing=$(git ls-remote origin "refs/tags/$tag")
if [ -n "$existing" ]; then
    printf '%s\n' 'The release tag already exists on origin.' >&2
    exit 1
fi
gh release create "$tag" --title "clip $tag" --target "$head" --generate-notes
