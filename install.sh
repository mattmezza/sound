#!/bin/sh
set -eu

version=${1:-latest}
valid_tag() {
    printf '%s\n' "$1" | LC_ALL=C grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'
}
if [ "$#" -gt 1 ] || { [ "$version" != latest ] && ! valid_tag "$version"; }; then
    echo 'Usage: install.sh [vX.Y.Z]' >&2
    exit 2
fi
case "$(uname -s):$(uname -m)" in
    Linux:x86_64) arch=x86_64 ;;
    Linux:aarch64|Linux:arm64) arch=aarch64 ;;
    *) echo 'Sound releases support Linux x86_64 and aarch64.' >&2; exit 1 ;;
esac
base=https://github.com/mattmezza/sound/releases
if [ "$version" = latest ]; then
    final=$(curl -fsSL -o /dev/null -w '%{url_effective}' "$base/latest")
    version=${final##*/}
    if ! valid_tag "$version"; then echo 'Sound has no published release.' >&2; exit 1; fi
fi
prefix=${PREFIX:-"$HOME/.local"}
case ${XDG_CONFIG_HOME:-} in
    /*) config=$XDG_CONFIG_HOME/sound ;;
    *) config=$HOME/.config/sound ;;
esac
case ${XDG_DATA_HOME:-} in
    /*) data=$XDG_DATA_HOME ;;
    *) data=$prefix/share ;;
esac
work=$(mktemp -d)
pending=
trap 'if [ -n "$pending" ]; then rm -f "$pending"; fi; rm -rf "$work"' EXIT
base=$base/download/$version
asset=sound-linux-$arch
for file in "$asset" "$asset.sha256" sound.desktop sound.svg sound-eq.service desktop.sha256; do
    curl -fsSL --retry 3 "$base/$file" -o "$work/$file"
done
(cd "$work" && sha256sum -c "$asset.sha256" desktop.sha256)
mkdir -p "$prefix/bin" "$config" "$data/applications" "$data/icons/hicolor/scalable/apps" "$data/systemd/user"
pending=$(mktemp "$prefix/bin/.sound.XXXXXX")
install -m 755 "$work/$asset" "$pending"
test "$("$pending" --version)" = "sound ${version#v}"
install -m 644 "$work/sound.desktop" "$data/applications/sound.desktop"
install -m 644 "$work/sound.svg" "$data/icons/hicolor/scalable/apps/sound.svg"
install -m 644 "$work/sound-eq.service" "$data/systemd/user/sound-eq.service"
if [ ! -e "$config/config.ini" ] && [ ! -L "$config/config.ini" ]; then
    "$pending" --print-config > "$work/config.ini"
    (set -C; umask 022; cat "$work/config.ini" > "$config/config.ini") || test -e "$config/config.ini"
fi
mv -f "$pending" "$prefix/bin/sound"
pending=
printf 'Installed Sound %s at %s\n' "$version" "$prefix/bin/sound"
