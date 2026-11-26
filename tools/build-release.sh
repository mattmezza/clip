#!/bin/sh
# Run in a fresh Alpine 3.23 container.
set -eu

tag=$1
output=$2
src=$(cd "$(dirname "$0")/.." && pwd)
test "$tag" = "v$(cat "$src/VERSION")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
jobs=$(getconf _NPROCESSORS_ONLN)
apk add --no-cache build-base pkgconf curl binutils \
    libx11-dev libx11-static libxfixes-dev libxcb-static libxdmcp-dev \
    sqlite-dev sqlite-static
cd "$work"

# Alpine's libxau-dev ships a shared library. Build the missing static archive.
xau=libXau-1.0.12
curl -fLsS --retry 3 -o "$xau.tar.xz" \
    "https://xorg.freedesktop.org/archive/individual/lib/$xau.tar.xz"
printf '%s  %s\n' 74d0e4dfa3d39ad8939e99bda37f5967aba528211076828464d2777d477fc0fb \
    "$xau.tar.xz" | sha256sum -c -
tar -xf "$xau.tar.xz"
(
    cd "$xau"
    ./configure --prefix=/usr/local --enable-static --disable-shared
    make -j "$jobs" install
)
export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig
make -C "$src" -j "$jobs" STATIC=1 BUILD="$work/build" LDFLAGS="-static -L/usr/local/lib"

mkdir -p "$output"
asset=clip-linux-$(uname -m)
strip -o "$output/$asset" "$work/build/clip"
readelf -lW "$output/$asset" > "$work/headers"
readelf -dW "$output/$asset" > "$work/dynamic"
if grep -Eq '[[:space:]]INTERP[[:space:]]' "$work/headers" || grep -Fq '(NEEDED)' "$work/dynamic"; then
    printf '%s\n' 'Release binary has dynamic dependencies.' >&2
    exit 1
fi
test "$("$output/$asset" --version)" = "clip ${tag#v}"
tar -czf "$output/$asset-support.tar.gz" -C "$src" \
    man/clip.1 man/clip.ini.5 completions/_clip tools/clip-launch config.ini LICENSE LICENSES
(cd "$output" && sha256sum "$asset" "$asset-support.tar.gz" > "$asset.sha256")
