#!/bin/sh
# Run in Alpine 3.23 with a read-only source tree and writable output directory.
set -eu

version=${1#v}
output=$(realpath "$2")
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
jobs=$(getconf _NPROCESSORS_ONLN)
if [ "$jobs" -gt 8 ]; then jobs=8; fi

apk add --no-cache build-base pkgconf binutils meson ninja curl xz libsndfile-dev m4 linux-headers gettext-dev \
    libx11-dev libx11-static libxcb-static \
    freetype-dev freetype-static harfbuzz-dev harfbuzz-static \
    bzip2-static libpng-static brotli-static zlib-static glib-static \
    gettext-static pcre2-static graphite2-static

mkdir "$work/pulse" "$work/sound"
sh "$src/tools/build-pulse.sh" "$work/pulse"
cd "$work"
source=libXau-1.0.12.tar.xz
curl -fsSL --retry 3 "https://www.x.org/releases/individual/lib/$source" -o "$source"
printf '%s  %s\n' 74d0e4dfa3d39ad8939e99bda37f5967aba528211076828464d2777d477fc0fb "$source" | sha256sum -c -
tar xf "$source"
(
    cd libXau-1.0.12
    ./configure --prefix=/usr/local --enable-static --disable-shared
    make -j "$jobs" install
)

export PKG_CONFIG_PATH=/usr/local/lib/pkgconfig
cd "$work/sound"
cp -R "$src"/Makefile "$src"/config.ini "$src"/src "$src"/assets "$src"/vendor .
make -j "$jobs" STATIC=1 VERSION="$version" PULSE_PREFIX="$work/pulse" \
    LDFLAGS="-static -Wl,--gc-sections,-Map,$work/link.map"
asset=sound-linux-$(uname -m)
strip -o "$output/$asset" build/sound

readelf -lW "$output/$asset" > "$work/program-headers"
readelf -dW "$output/$asset" > "$work/dynamic-section"
if grep -q ' INTERP ' "$work/program-headers" || grep -q '(NEEDED)' "$work/dynamic-section"; then
    echo 'Sound release binary has dynamic dependencies.' >&2
    exit 1
fi
test "$("$output/$asset" --version)" = "sound $version"
if grep -Eq '^/.*lib(glib-2\.0|intl|sndfile)\.a\(' "$work/link.map"; then
    echo 'Unexpected GLib, libintl or libsndfile objects in the release binary.' >&2
    exit 1
fi

relink="$work/$asset-relink"
mkdir -p "$relink/objects" "$relink/sources" "$relink/notices"
find build -name '*.o' | sort | while read -r object; do
    destination=$relink/objects/${object#build/}
    mkdir -p "$(dirname "$destination")"
    cp "$object" "$destination"
done
cp "$work/pulse/"*.tar.xz "$work/$source" "$relink/sources/"
cp "$work/pulse/LICENSE" "$relink/notices/PULSE-LICENSE"
cp "$work/pulse/LGPL" "$relink/notices/PULSE-LGPL"
cp "$src/LICENSE" "$src"/assets/*-LICENSE "$relink/notices/"
cp -R "$src/assets/licenses" "$relink/notices/"
cp "$src/vendor/cui/LICENSE" "$relink/notices/CUI-LICENSE"
cp "$src/vendor/cui/third_party/clay/LICENSE" "$relink/notices/CLAY-LICENSE"
cp "$src/vendor/cui/third_party/nanosvg/LICENSE" "$relink/notices/NANOSVG-LICENSE"
cp "$src/vendor/cui/third_party/unicode/17.0.0/LICENSE.txt" "$relink/notices/UNICODE-LICENSE"
cp "$src/tools/build-pulse.sh" "$relink/"
cp "$src/tools/relink.txt" "$relink/README.txt"
apk info -v > "$relink/packages"
tar -czf "$output/$asset-relink.tar.gz" -C "$work" "$asset-relink"

(
    cd "$output"
    sha256sum "$asset" > "$asset.sha256"
)
