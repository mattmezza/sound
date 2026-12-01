#!/bin/sh
# Regenerate the embedded 24x24 alpha masks from Heroicons 2.2.0.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
base=https://raw.githubusercontent.com/tailwindlabs/heroicons/v2.2.0/optimized/24/outline
for icon in speaker-wave speaker-x-mark microphone play circle-stack check arrow-left chevron-right adjustments-horizontal; do
    curl -fsSL --retry 3 "$base/$icon.svg" -o "$work/$icon.svg"
    sed 's/stroke="currentColor"/stroke="white"/g' "$work/$icon.svg" |
        rsvg-convert -w 24 -h 24 |
        magick png:- -alpha extract -depth 8 gray:- >> "$work/icons.alpha"
done
cp "$work/icons.alpha" assets/icons.alpha
cp "$work/speaker-wave.svg" assets/sound.svg
