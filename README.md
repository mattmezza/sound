# Sound

A fast X11 audio mixer for PipeWire and PulseAudio. Sound is written in C11
with [CUI](https://github.com/mattmezza/cui) and fits alongside
[mwm](https://github.com/mattmezza/mwm) and [Launch](https://github.com/mattmezza/launch).

![Sound's Output tab shows the default speakers in use and a second output with its own volume](media/output.png)

## Install

Build locally with a C11 compiler, Make, pkg-config, and the development
packages for Xlib, FreeType, HarfBuzz, and libpulse.

```sh
sudo make clean install
```

For a user install, run `make clean install PREFIX="$HOME/.local"` and ensure
`~/.local/bin` is on your PATH. Run `sound` to open the mixer. The CLI can run
from a terminal or script without an X11 display.

For published releases on Linux x86-64 and AArch64, use the same command to
install or upgrade. The installer verifies SHA-256 checksums, updates the
executable atomically, and preserves existing configuration.

```sh
curl -fsSL https://raw.githubusercontent.com/mattmezza/sound/main/install.sh | sh
```

Append `-s -- v0.1.0` to `sh` to select a published version. The release
executable is statically linked and still connects to your system’s X11 and
PulseAudio-compatible audio socket. PipeWire provides that socket through
`pipewire-pulse`.

## Mix and route audio

- **Playback** and **Recording** show a stream’s device, volume, and mute state.
  Use **Move to...** to reroute it.
- **Output** and **Input** show the default and which devices have active
  streams. Use **Make default** on a device’s row. Open **Details...** to
  change ports, adjust balance, or open its equalizer.
- **Input → Details... → Start test** opens a peak meter. Stopping the test or
  leaving the page closes its capture stream. A Bluetooth headset can switch
  profiles while its microphone is in use.
- **Profiles** selects card modes, including those exposed for Bluetooth headsets.
  The audio server handles device discovery and Bluetooth pairing.

Use **1–5** to switch tabs, **Tab** to focus controls, arrow keys to adjust a
focused slider, **Esc** to go back or close the mixer, and **Ctrl+W** to close
from any page. Scroll over the volume percentage to adjust it in configurable
steps. Right-click the percentage to switch between 0% and 100%. The readout
shows gain in dB when the server supports it. The meter shows the signal peak.
Amplification above 100% requires an explicit `max_volume` setting.

| Playback | Input test |
| --- | --- |
| ![Playback shows a music stream, its route and its level meter](media/playback.png) | ![The input device details show the microphone test and its peak meter](media/input.png) |

## Equalize a device

Open **Output** or **Input**, then **Details... → Equalizer...**. Choose one
of five presets or adjust six bands from −12 to +12 dB. **Enable EQ** applies
the curve. Changes apply live while enabled, and **Bypass** returns to the
direct route and keeps the curve. Boosts add automatic headroom.

![Sound’s six-band equalizer shows a custom curve for the speakers](media/equalizer.png)

EQ works on local mono and stereo devices with PipeWire and WirePlumber 0.5
or later. It uses `pipewire`, `pw-cli`, `pw-metadata`, the filter-chain module,
and PipeWire’s built-in filter-graph plugin. Monitor sources,
surround layouts, and devices already built from linked virtual nodes are
outside the EQ controls. The mixer itself also works on PulseAudio.
[WirePlumber smart filters](https://pipewire.pages.freedesktop.org/wireplumber/policies/smart_filters.html)

Curves are saved per PipeWire device name in
`${XDG_STATE_HOME:-$HOME/.local/state}/sound/eq`. Enabled curves stay active
after Sound closes. On systemd desktops, enable automatic restoration once
with `systemctl --user enable --now sound-eq.service`. On other setups,
run `sound eq restore` after PipeWire and WirePlumber start.

~~~sh
sound eq presets
sound eq output @default preset Bass
sound eq input @default set -4 -2 0 2 3 0
sound eq output @default status
sound eq output @default off
sound eq output @default on
~~~

`status` returns JSON with the saved enable state, whether the filter is
running, and each band’s frequency and gain.

## Configure

`config.ini` lists every default. Copy it to
`${XDG_CONFIG_HOME:-$HOME/.config}/sound/config.ini`, or run
`sound --print-config` for the same file. Uncomment only the settings you
want to set explicitly. Use `--config FILE` to load a different file.
The config directory can be managed with GNU Stow.

The mixer follows the X11 session DPI by default. It uses XSETTINGS `Xft/DPI`
when available, then Xresources `Xft.dpi`, with 96 DPI as the default. Changes
resize the mixer and its controls while it is open. Set `[ui] scale` to an
explicit factor such as `2.0` to override the session DPI, or use `auto` to
follow it again.

The theme starts with built-in defaults, then reads global Xresources,
`mwm.*`, and `sound.*`. Explicit INI settings take precedence. Set resources
such as `sound.accent`, `sound.cornerRadius`, and `sound.font` to customize
Sound. Color and radius changes from `xrdb -merge` apply live. Restart Sound to
change fonts or reload the INI. Geist and Geist Mono are embedded. Font
overrides accept absolute paths. The resource precedence follows
[Pinpass](https://github.com/mattmezza/pinpass).

## Script it

```sh
sound status --json
sound watch --json
sound output @default volume +5%
sound input @default mute toggle
sound input @default test 2
sound output alsa_output.example default
sound playback 42 move @default
sound profile bluez_card.example set a2dp-sink
sound --tab input
```

`status --json` returns the complete inventory, including monitor sources,
ports, and profiles. `watch --json` emits one JSON object per line, starting
with an initial snapshot. Both carry `schema_version`. Use the reported
device or card name and the current numeric ID for a stream. `@default`
resolves to the default device in the requested direction. Input tests report
the highest peak for the requested 1–30 seconds in JSON. Mutating commands
wait for server acknowledgment and report failure with a nonzero exit code.
Run `sound --help` for the command list.

Add this workflow to Launch’s config for device pickers, mute, and volume
actions.

```ini
[workflow Sound]
keywords=sound audio volume mixer microphone input output sink source headphones
command=sound launch
menu=true
```

Device selection and quick actions stay in the palette with Launch's
[in-window workflow support](https://github.com/mattmezza/launch/commit/82846f2).
`sound launch` also works as a standalone Launch picker.

## Build and release

`make check` uses Xvfb, xdotool, xwd, xprop, xsettingsd, Python 3, and a private audio session.
Install native PulseAudio or the PipeWire and WirePlumber tools, plus
`pactl`, `paplay`, and `parec`. With both servers installed, set
`SOUND_TEST_BACKEND=pipewire` to exercise EQ with virtual devices and
synthetic audio. Set `SOUND_TEST_LAUNCH` to a Launch executable to test the
in-window workflow.

`make release name=v0.1.0` pushes a version tag from a commit on `origin/main`.
GitHub Actions verifies static builds on both architectures and publishes the
executables, checksums, installer, and relink archives after both tests pass.

Sound’s code is [MIT licensed](LICENSE). The release archives include notices
and relink inputs for the bundled libraries.
