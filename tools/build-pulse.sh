#!/bin/sh
# Build the PulseAudio client archives in a musl build environment.
set -eu

out=$(realpath "$1")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
source=pulseaudio-17.0.tar.xz
packaged=$(CDPATH= cd -- "$(dirname "$0")" && pwd)/sources/$source
cd "$work"
if [ -f "$packaged" ]; then
    cp "$packaged" "$source"
else
    curl -fsSL --retry 3 "https://freedesktop.org/software/pulseaudio/releases/$source" -o "$source"
fi
printf '%s  %s\n' 053794d6671a3e397d849e478a80b82a63cb9d8ca296bd35b73317bb5ceb87b5 "$source" | sha256sum -c -
tar xf "$source"
cd pulseaudio-17.0
sed -i "s/shared_library('pulse',/static_library('pulse',/; /version : libpulse_version,/d; /install_rpath : privlibdir,/d; /vs_module_defs :/d" src/pulse/meson.build
sed -i "s/shared_library('pulsecommon-'/static_library('pulsecommon-'/" src/meson.build
# The mixer handles error strings and does not ship PulseAudio translation catalogs.
sed -i "/cdata.set('ENABLE_NLS', 1)/d" meson.build
meson setup build --buildtype=release --auto-features=disabled \
    -Ddaemon=false -Dtests=false -Dman=false -Ddoxygen=false -Ddatabase=simple \
    -Dbashcompletiondir=no -Dzshcompletiondir=no
ninja -C build src/pulse/libpulse.a src/libpulsecommon-17.0.a
mkdir -p "$out/include/pulse" "$out/lib"
cp src/pulse/*.h build/src/pulse/version.h "$out/include/pulse/"
cp build/src/pulse/libpulse.a build/src/libpulsecommon-17.0.a "$out/lib/"
cp LICENSE LGPL* "$out/"
cp "../$source" "$out/"
