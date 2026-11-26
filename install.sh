#!/bin/sh
set -eu

if [ "$#" -gt 1 ] || [ "${1:-}" = --help ]; then
    printf '%s\n' 'Usage: sh install.sh [vX.Y.Z]' 'Set PREFIX to choose an install directory (default: ~/.local).'
    [ "$#" -le 1 ]
    exit
fi
if [ "$(uname -s)" != Linux ]; then
    printf '%s\n' 'clip release binaries require Linux.' >&2
    exit 1
fi
case "$(uname -m)" in
    x86_64|aarch64) arch=$(uname -m) ;;
    *) printf '%s\n' 'clip releases support x86_64 and aarch64.' >&2; exit 1 ;;
esac

repo=https://github.com/mattmezza/clip/releases
prefix=${PREFIX:-${HOME:?set HOME or PREFIX}/.local}
tag=${1:-}
if [ -z "$tag" ]; then
    latest=$(curl -fLsS --retry 3 -o /dev/null -w '%{url_effective}' "$repo/latest")
    case "$latest" in
        "$repo"/tag/*) tag=${latest##*/} ;;
        *) printf '%s\n' 'Could not find the latest clip release.' >&2; exit 1 ;;
    esac
fi
if ! printf '%s\n' "$tag" | grep -Eq '^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$'; then
    printf '%s\n' 'Expected a release tag in the form vX.Y.Z.' >&2
    exit 1
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
asset=clip-linux-$arch
for file in "$asset" "$asset-support.tar.gz" "$asset.sha256"; do
    curl -fLsS --retry 3 -o "$work/$file" "$repo/download/$tag/$file"
done
(
    cd "$work"
    sha256sum -c "$asset.sha256"
    tar -xzf "$asset-support.tar.gz"
)
install -d "$prefix/bin" "$prefix/share/man/man1" "$prefix/share/man/man5" \
    "$prefix/share/zsh/site-functions" "$prefix/share/clip"
install -m 644 "$work/man/clip.1" "$prefix/share/man/man1/"
install -m 644 "$work/man/clip.ini.5" "$prefix/share/man/man5/"
install -m 644 "$work/completions/_clip" "$prefix/share/zsh/site-functions/"
install -m 644 "$work/config.ini" "$work/LICENSE" "$prefix/share/clip/"
cp -R "$work/LICENSES" "$prefix/share/clip/"
if [ -f "$work/tools/clip-launch" ]; then
    install -m 755 "$work/tools/clip-launch" "$prefix/bin/clip-launch"
fi
# Rename within the destination directory so a running daemon can keep its old executable.
next=$(mktemp "$prefix/bin/.clip.XXXXXX")
trap 'rm -rf "$work"; rm -f "$next"' EXIT
install -m 755 "$work/$asset" "$next"
mv -f "$next" "$prefix/bin/clip"
printf 'Installed clip %s to %s/bin/clip\n' "$tag" "$prefix"
