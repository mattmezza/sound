#!/usr/bin/env python3
"""Exercise the CLI and X11 mixer using a private audio session."""

import contextlib
import json
import math
import os
import select
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import wave


BINARY = Path(sys.argv[1]).resolve()


def command(*args, env=None, check=True):
    return subprocess.run(
        [str(arg) for arg in args],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=check,
        timeout=5,
    )


def await_result(probe, description, seconds=4):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        result = probe()
        if result:
            return result
        time.sleep(0.06)
    raise AssertionError(f"Timed out waiting for {description}")


@contextlib.contextmanager
def process(args, env, log, **kwargs):
    with open(log, "w") as stderr:
        proc = subprocess.Popen(
            args, env=env, stderr=stderr, start_new_session=True, **kwargs
        )
        try:
            yield proc
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(2)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()


def server(stack, root, env):
    socket = root / "pulse" / "native"
    socket.parent.mkdir(exist_ok=True)
    env["PULSE_SERVER"] = f"unix:{socket}"
    env["XDG_RUNTIME_DIR"] = str(root)
    env["XDG_CONFIG_HOME"] = str(root / "config")
    env["XDG_STATE_HOME"] = str(root / "state")
    env["XDG_CACHE_HOME"] = str(root / "cache")
    env.pop("PULSE_COOKIE", None)
    env["PIPEWIRE_RUNTIME_DIR"] = str(root)
    env["PIPEWIRE_REMOTE"] = "pipewire-0"
    env["GIO_USE_VFS"] = "local"
    env["GVFS_DISABLE_FUSE"] = "1"
    backend = None
    if os.environ.get("SOUND_TEST_BACKEND") != "pipewire" and shutil.which("pulseaudio"):
        stack.enter_context(process(
            ["pulseaudio", "-n", "--daemonize=no", "--use-pid-file=no",
             "--exit-idle-time=-1", "--log-target=stderr",
             "--load", f"module-native-protocol-unix socket={socket} auth-anonymous=1"],
            env, root / "server.log",
        ))
    else:
        config = root / "config" / "wireplumber" / "wireplumber.conf.d"
        config.mkdir(parents=True, exist_ok=True)
        (config / "00-sound-test.conf").write_text(
            "wireplumber.profiles = { main = { hardware.audio = disabled "
            "hardware.bluetooth = disabled hardware.video-capture = disabled } }\n"
        )
        backend = stack.enter_context(process(["pipewire"], env, root / "pipewire.log"))
        await_result(lambda: (root / "pipewire-0").is_socket(), "private PipeWire socket")
        bus = root / "session.conf"
        bus.write_text(
            '<busconfig><type>session</type><listen>unix:tmpdir=/tmp</listen>'
            '<auth>EXTERNAL</auth><policy context="default">'
            '<allow send_destination="*"/><allow receive_sender="*"/><allow own="*"/>'
            '</policy></busconfig>'
        )
        stack.enter_context(process(
            ["dbus-run-session", "--config-file", str(bus), "--", "wireplumber"],
            env, root / "wireplumber.log"
        ))
        stack.enter_context(process(["pipewire-pulse"], env, root / "server.log"))

    await_result(
        lambda: socket.is_socket() and command("pactl", "info", env=env, check=False).returncode == 0,
        "private Pulse socket",
    )
    return backend


def sink(env, name, label):
    return command(
        "pactl", "load-module", "module-null-sink", f"sink_name={name}",
        f'sink_properties=device.description="{label}"', env=env,
    ).stdout.strip()


def make_tone(path):
    with wave.open(str(path), "wb") as file:
        file.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
        tone = [int(12000 * math.sin(2 * math.pi * 440 * i / 16000)) for i in range(16000)]
        file.writeframes(struct.pack("<16000h", *tone) * 60)


def read_status(env):
    return json.loads(command(BINARY, "status", "--json", env=env).stdout)


def find(state, kind, name):
    return next((row for row in state[kind] if row["name"] == name), None)


def select_window(env):
    result = command("xdotool", "search", "--onlyvisible", "--class", "^Sound$", env=env, check=False)
    return result.stdout.strip().split()[0] if result.stdout.strip() else None


def click(window, x, y, env, button=1):
    command("xdotool", "mousemove", "--window", window, x, y, "click", button, env=env)
    time.sleep(0.13)


def snapshot(window, target, env):
    data = subprocess.check_output(["xwd", "-silent", "-id", window], env=env, timeout=4)
    if not target or not os.environ.get("SOUND_SCREENSHOTS"):
        return data
    directory = Path(os.environ["SOUND_SCREENSHOTS"]).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    subprocess.run(["magick", "xwd:-", str(directory / target)], input=data, check=True)
    return data


def dpi_test(root, audio_env):
    env = audio_env.copy()
    config = root / "dpi.ini"
    settings = root / "xsettingsd.conf"
    mixer_log = root / "dpi-mixer.log"
    config.write_text("[ui]\nscale = auto\nanimations = false\n[audio]\nshow_virtual = true\nmeters = false\n")

    def resource_dpi(dpi):
        command("xprop", "-root", "-f", "RESOURCE_MANAGER", "8s", "-set", "RESOURCE_MANAGER",
                f"Xft.dpi: {dpi}", env=env)

    def geometry(window, ui, width, height):
        def matches():
            assert ui.poll() is None, mixer_log.read_text()
            result = command("xdotool", "getwindowgeometry", "--shell", window, env=env).stdout
            return f"WIDTH={width}\n" in result and f"HEIGHT={height}\n" in result

        await_result(matches, f"DPI-scaled {width}×{height} window")

    def close(window, ui):
        command("xdotool", "windowfocus", window, "key", "ctrl+w", env=env)
        assert ui.wait(4) == 0, mixer_log.read_text()

    with process(["Xvfb", "-displayfd", "1", "-screen", "0", "7680x4320x24", "-nolisten", "tcp", "-noreset"],
                 env, root / "dpi-xvfb.log", stdout=subprocess.PIPE, text=True) as display:
        ready, _, _ = select.select([display.stdout], [], [], 4)
        assert ready, "8K Xvfb did not start"
        number = display.stdout.readline().strip()
        assert number.isdecimal(), (root / "dpi-xvfb.log").read_text()
        env["DISPLAY"] = f":{number}"

        args = [BINARY, "--config", config, "--tab", "output"]
        resource_dpi(120)
        with process(args, env, mixer_log) as ui:
            window = await_result(lambda: select_window(env), "mixer on the 8K display")
            geometry(window, ui, 900, 700)
            resource_dpi(192)
            geometry(window, ui, 1440, 1120)

            settings.write_text(f"Xft/DPI {384 * 1024}\n")
            with process(["xsettingsd", "-c", settings], env, root / "xsettingsd.log") as manager:
                geometry(window, ui, 2880, 2240)
                hints = command("xprop", "-id", window, "WM_NORMAL_HINTS", env=env).stdout
                assert "2040 by 1360" in hints, hints
                command(BINARY, "output", "@default", "volume", 70, env=env)

                def scaled_volume():
                    click(window, 250 * 4, 244 * 4, env)
                    value = find(read_status(env), "output", "sound_speakers")["volume_percent"]
                    return 36 <= value <= 47

                await_result(scaled_volume, "volume change using the 400% slider")
                settings.write_text(f"Xft/DPI {144 * 1024}\n")
                manager.send_signal(signal.SIGHUP)
                geometry(window, ui, 1080, 840)

            geometry(window, ui, 1440, 1120)
            resource_dpi("invalid")
            geometry(window, ui, 720, 560)
            close(window, ui)

        config.write_text("[ui]\nscale = 1.0\n")
        resource_dpi(384)
        with process(args, env, mixer_log) as ui:
            window = await_result(lambda: select_window(env), "mixer with a fixed scale")
            geometry(window, ui, 720, 560)
            close(window, ui)


def graph(env):
    objects = json.loads(command("pw-dump", env=env).stdout)
    nodes = {
        row["id"]: row["info"]["props"]["node.name"]
        for row in objects
        if row["type"].endswith(":Node") and "node.name" in row["info"]["props"]
    }
    return {
        (nodes.get(row["info"]["output-node-id"]), nodes.get(row["info"]["input-node-id"]))
        for row in objects if row["type"].endswith(":Link")
    }


def has_link(env, source, target):
    return any(a and b and a.startswith(source) and b.startswith(target) for a, b in graph(env))


def eq(env, direction, device, *args):
    result = command(BINARY, "eq", direction, device, *args, env=env, check=False)
    assert result.returncode == 0, (result.args, result.stderr)
    return result.stdout


def eq_status(env, direction, device):
    return json.loads(eq(env, direction, device, "status"))


def rms(file):
    time.sleep(0.25)
    start = file.stat().st_size
    await_result(lambda: file.stat().st_size > start + 13500, "audio samples")
    with file.open("rb") as stream:
        stream.seek(-12000, os.SEEK_END)
        frames = struct.unpack("<6000h", stream.read(12000))
    return math.sqrt(sum(x * x for x in frames) / len(frames))


def eq_test(env, root, speakers_module, playback_id, tone):
    assert command(BINARY, "eq", "presets", env=env).stdout.splitlines() == ["Flat", "Bass", "Warm", "Voice", "Bright"]
    command(BINARY, "output", "sound_speakers", "volume", 100, env=env)
    command(BINARY, "playback", playback_id, "volume", 100, env=env)
    speakers = find(read_status(env), "output", "sound_speakers")["id"]
    capture = root / "output.wav"
    with process(
        ["pw-cat", "--record", "--target", "0", "--latency", "20ms", "--channels", "1",
         "--format", "s16", "--properties", '{"node.name":"sound-tap"}', str(capture)],
        env, root / "output-tap.log",
    ):
        await_result(lambda: "sound-tap:input_MONO" in command("pw-link", "-i", env=env).stdout,
                     "unconnected output tap")
        command("pw-link", "sound_speakers:monitor_FL", "sound-tap:input_MONO", env=env)
        flat = rms(capture)
        assert flat > 1000, flat

        assert not eq_status(env, "output", "sound_speakers")["enabled"]
        eq(env, "output", "sound_speakers", "set", 0, 0, -12, 0, 0, 0)
        await_result(lambda: has_link(env, "Music player", "sound.eq.out-"), "playing stream through output EQ")
        cut = rms(capture)
        assert 0.15 < cut / flat < 0.45, (flat, cut)
        data = read_status(env)
        assert data["default_output"] == "sound_speakers"
        assert len(data["output"]) == 2 and not any("sound.eq." in row["name"] for row in data["input"])
        assert find(data, "playback", "Evening mix")["target_id"] == speakers
        eq(env, "output", "sound_speakers", "preset", "Flat")
        assert 0.85 < rms(capture) / flat < 1.15, "live band update"
        assert not eq_status(env, "output", "sound_headphones")["enabled"]

        command(BINARY, "playback", playback_id, "move", "sound_headphones", env=env)
        await_result(lambda: has_link(env, "Music player", "sound_headphones"), "move off equalized output")
        command(BINARY, "playback", playback_id, "move", "sound_speakers", env=env)
        await_result(lambda: has_link(env, "Music player", "sound.eq.out-"), "move to equalized output")
        eq(env, "output", "sound_speakers", "off")
        await_result(lambda: has_link(env, "Music player", "sound_speakers"), "output bypass")
        assert not eq_status(env, "output", "sound_speakers")["running"]

    # A native mono source has the same graph shape as a hardware microphone.
    command("pw-cli", "create-node", "adapter",
            '{ factory.name = support.null-audio-sink node.name = sound_mono '
            'node.description = "Test mic" media.class = Audio/Source/Virtual object.linger = true '
            'audio.channels = 1 audio.position = [ MONO ] '
            'adapter.auto-port-config = { mode = dsp monitor = true position = preserve } }', env=env)
    await_result(lambda: find(read_status(env), "input", "sound_mono"), "mono input")
    with process(
        ["pw-cat", "--playback", "--target", "0", "--latency", "20ms",
         "--properties", '{"node.name":"sound-mic-tone"}', str(tone)],
        env, root / "input-tone.log",
    ):
        await_result(lambda: "sound-mic-tone:output_MONO" in command("pw-link", "-o", env=env).stdout,
                     "microphone tone port")
        command("pw-link", "sound-mic-tone:output_MONO", "sound_mono:input_MONO", env=env)

        def capture_input(source, name):
            capture = root / f"{name}.raw"
            with capture.open("wb") as samples, process(
                ["parec", "--device=sound_mono", "--raw", "--format=s16le", "--rate=48000", "--channels=1",
                 "--latency-msec=25", "--stream-name=EQ test"], env, root / f"{name}.log", stdout=samples,
            ):
                await_result(lambda: has_link(env, source, "parec"), f"{name} capture route")
                rows = read_status(env)
                microphone = find(rows, "input", "sound_mono")["id"]
                assert find(rows, "recording", "EQ test")["target_id"] == microphone, rows["recording"]
                return rms(capture)

        flat = capture_input("sound_mono", "flat")
        assert flat > 1000, flat
        eq(env, "input", "sound_mono", "set", 0, 0, -12, 0, 0, 0)
        cut = capture_input("sound.eq.in-", "equalized")
        assert 0.08 < cut / flat < 0.45, (flat, cut)
        eq(env, "input", "sound_mono", "off")
        assert 0.85 < capture_input("sound_mono", "bypassed") / flat < 1.15, "input bypass level"
        assert eq_status(env, "input", "sound_mono")["bands"][2]["gain_db"] == -12

    with process([BINARY, "--tab", "output"], env, root / "eq-ui.log") as ui:
        window = await_result(lambda: select_window(env), "EQ user interface")
        command("xdotool", "windowfocus", window, env=env)
        time.sleep(0.25)
        click(window, 632, 203, env)
        click(window, 548, 202, env)
        click(window, 152, 240, env)  # Bass
        click(window, 643, 201, env)  # Enable EQ
        await_result(lambda: eq_status(env, "output", "sound_speakers")["running"], "GUI enabled EQ")
        assert eq_status(env, "output", "sound_speakers")["bands"][0]["gain_db"] == 6
        click(window, 440, 336, env)
        await_result(lambda: eq_status(env, "output", "sound_speakers")["bands"][2]["gain_db"] > 0,
                     "live EQ gain from the slider")
        time.sleep(0.25)
        snapshot(window, "equalizer.png", env)
        click(window, 653, 200, env)
        await_result(lambda: not eq_status(env, "output", "sound_speakers")["enabled"], "GUI bypass")
        click(window, 643, 201, env)
        await_result(lambda: eq_status(env, "output", "sound_speakers")["running"], "GUI re-enabled EQ")
        command("xdotool", "key", "ctrl+w", env=env)
        assert ui.wait(4) == 0
    assert has_link(env, "Music player", "sound.eq.out-"), "EQ stopped with the GUI"
    command("pactl", "unload-module", speakers_module, env=env)
    await_result(lambda: not has_link(env, "sound.eq.out-", "sound_speakers"), "detached EQ route")
    sink(env, "sound_speakers", "Speakers")
    await_result(lambda: has_link(env, "sound.eq.out-", "sound_speakers"), "EQ reconnect by device name")


def launch_test(env, root, executable):
    settings = root / "config" / "launch"
    settings.mkdir()
    (settings / "config.ini").write_text(
        f"[workflow Sound controls]\ncommand={BINARY} launch\nmenu=true\n"
    )
    with process([executable], env, root / "launch.log") as launcher:
        def palette():
            return command("xdotool", "search", "--onlyvisible", "--name", "^Launch$",
                           env=env, check=False).stdout.strip()

        window = await_result(palette, "Launch palette")

        def choose(text):
            command("xdotool", "type", text, env=env)
            command("xdotool", "key", "Return", env=env)
            time.sleep(0.18)
            assert palette() == window and launcher.poll() is None

        choose("Sound controls")
        choose("Switch output")
        choose("Headphones")
        assert read_status(env)["default_output"] == "sound_headphones"
        command("xdotool", "key", "Escape", env=env)
        choose("Switch output")
        choose("Speakers")
        assert read_status(env)["default_output"] == "sound_speakers"
        command("xdotool", "key", "Escape", env=env)
        command("xdotool", "type", "Open mixer", env=env)
        command("xdotool", "key", "Return", env=env)
        assert launcher.wait(4) == 0
        mixer = await_result(lambda: select_window(env), "mixer opened from Launch")
        command("xdotool", "windowfocus", mixer, "key", "ctrl+w", env=env)
        await_result(lambda: not select_window(env), "mixer closed")


def main():
    with tempfile.TemporaryDirectory(prefix="sound-check-") as directory, contextlib.ExitStack() as stack:
        root = Path(directory)
        env = os.environ.copy()
        audio_session = stack.enter_context(contextlib.ExitStack())
        backend = server(audio_session, root, env)
        settings = Path(env["XDG_CONFIG_HOME"]) / "sound"
        settings.mkdir(parents=True)
        (settings / "config.ini").write_text("[audio]\nshow_virtual = true\n")
        speakers_module = sink(env, "sound_speakers", "Speakers")
        sink(env, "sound_headphones", "Headphones")
        command("pactl", "set-default-sink", "sound_speakers", env=env)
        command(
            "pactl", "load-module", "module-remap-source", "master=sound_speakers.monitor",
            "source_name=sound_microphone", "source_properties=device.description=Microphone", env=env,
        )
        await_result(lambda: find(read_status(env), "input", "sound_microphone"), "virtual microphone")
        command("pactl", "set-default-source", "sound_microphone", env=env)
        def defaults():
            state = read_status(env)
            if state["default_output"] == "sound_speakers" and state["default_input"] == "sound_microphone":
                return state
            return None

        state = await_result(defaults, "the initial default devices")
        assert state["schema_version"] == 1
        assert state["default_output"] == "sound_speakers", state
        assert state["default_input"] == "sound_microphone", state
        assert len(state["output"]) == 2, state
        assert command(BINARY, "--print-config").stdout.startswith("# Sound")
        assert command(BINARY, "output", "@default", "volume", "140%", env=env, check=False).returncode != 0

        command(BINARY, "output", "@default", "volume", "42%", env=env)
        await_result(lambda: abs(find(read_status(env), "output", "sound_speakers")["volume_percent"] - 42) < 1,
                     "initial volume update")
        command(BINARY, "output", "@default", "mute", "on", env=env)
        assert find(read_status(env), "output", "sound_speakers")["muted"]
        command(BINARY, "output", "@default", "mute", "off", env=env)
        command(BINARY, "output", "@default", "balance", "-40", env=env)
        await_result(lambda: abs(find(read_status(env), "output", "sound_speakers")["balance"] + 40) < 1,
                     "initial balance update")
        command(BINARY, "output", "@default", "balance", "0", env=env)

        with process([BINARY, "watch", "--json"], env, root / "watch.log",
                     stdout=subprocess.PIPE, text=True) as watcher:
            assert json.loads(watcher.stdout.readline())["default_output"] == "sound_speakers"
            command(BINARY, "output", "sound_headphones", "default", env=env)
            ready, _, _ = select.select([watcher.stdout], [], [], 4)
            assert ready, "watch did not receive an event"
            assert json.loads(watcher.stdout.readline())["default_output"] == "sound_headphones"
        command(BINARY, "output", "sound_speakers", "default", env=env)

        tone = root / "tone.wav"
        make_tone(tone)
        playback = stack.enter_context(process(
            ["paplay", "--device=sound_speakers", "--client-name=Music player",
             "--stream-name=Evening mix", str(tone)], env, root / "playback.log"
        ))
        stream = await_result(
            lambda: find(read_status(env), "playback", "Evening mix"), "playback stream"
        )
        peak = json.loads(command(BINARY, "input", "@default", "test", "2", env=env).stdout)
        assert peak["peak"] > 0 and peak["peak_dbfs"] < 0, peak

        port = find(read_status(env), "output", "sound_headphones")
        command(BINARY, "playback", stream["id"], "move", "sound_headphones", env=env)
        await_result(
            lambda: any(row["target_id"] == port["id"] for row in read_status(env)["playback"]),
            "playback route change",
        )
        command(BINARY, "playback", stream["id"], "move", "sound_speakers", env=env)
        command(BINARY, "playback", stream["id"], "volume", "66%", env=env)

        recorder = stack.enter_context(process(
            ["parec", "--device=sound_speakers.monitor", "--client-name=Recorder",
             "--stream-name=Input recording"], env, root / "recording.log", stdout=subprocess.DEVNULL
        ))
        recording = await_result(
            lambda: next(iter(read_status(env)["recording"]), None), "recording stream"
        )
        command(BINARY, "recording", recording["id"], "move", "sound_headphones.monitor", env=env)
        target = find(read_status(env), "input", "sound_headphones.monitor")["id"]
        await_result(
            lambda: any(row["target_id"] == target for row in read_status(env)["recording"]),
            "recording route change",
        )
        recorder.terminate()
        recorder.wait(4)

        with process([BINARY, "--tab", "playback"], env, root / "mixer.log") as ui:
            def mixer_window():
                assert ui.poll() is None, (root / "mixer.log").read_text()
                return select_window(env)

            window = await_result(mixer_window, "Sound X11 window")
            properties = command("xprop", "-id", window, "WM_CLASS", "_NET_WM_WINDOW_TYPE", env=env).stdout
            assert '"sound", "Sound"' in properties and "_NET_WM_WINDOW_TYPE_DIALOG" in properties, properties
            geometry = command("xdotool", "getwindowgeometry", "--shell", window, env=env).stdout
            assert all(f"{key}={value}\n" in geometry for key, value in
                       {"X": 280, "Y": 170, "WIDTH": 720, "HEIGHT": 560}.items()), geometry
            command("xdotool", "windowfocus", window, env=env)
            time.sleep(0.45)
            playback_image = snapshot(window, "playback.png", env)
            command("xdotool", "key", "3", env=env)
            time.sleep(0.55)
            output_image = snapshot(window, "output.png", env)
            assert playback_image != output_image, "Tab did not redraw"
            assert ui.poll() is None
            click(window, 250, 244, env)
            level = find(read_status(env), "output", "sound_speakers")["volume_percent"]
            assert 36 <= level <= 47, level
            def volume():
                return find(read_status(env), "output", "sound_speakers")["volume_percent"]

            click(window, 604, 248, env, 4)
            await_result(lambda: abs(volume() - level - 5) < 0.1, "wheel on percent readout")
            click(window, 250, 244, env, 5)
            click(window, 651, 248, env, 5)
            assert abs(volume() - level - 5) < 0.1, volume()
            click(window, 604, 248, env, 3)
            await_result(lambda: volume() == 0, "right click to zero")
            click(window, 604, 248, env, 3)
            await_result(lambda: volume() == 100, "right click to 100 percent")
            click(window, 480, 317, env)
            await_result(lambda: read_status(env)["default_output"] == "sound_headphones", "Make default button")
            command(BINARY, "output", "sound_speakers", "default", env=env)
            time.sleep(0.2)
            command(BINARY, "output", "sound_speakers", "volume", str(level), env=env)
            click(window, 557, 203, env)
            await_result(lambda: find(read_status(env), "output", "sound_speakers")["muted"],
                         "GUI mute update")
            command(BINARY, "output", "sound_speakers", "mute", "off", env=env)
            click(window, 632, 203, env)
            detail_image = snapshot(window, None, env)
            assert detail_image != output_image, "Details did not open"
            command("xdotool", "key", "Escape", env=env)
            time.sleep(0.15)
            assert ui.poll() is None, "Escape should return from the details"
            command("xdotool", "key", "4", env=env)
            time.sleep(0.2)
            click(window, 632, 203, env)
            def input_test_open():
                result = command("pactl", "-f", "json", "list", "source-outputs", env=env)
                microphone = find(read_status(env), "input", "sound_microphone")["id"]
                return any(
                    row["properties"].get("sound.internal.meter") == "1" and int(row["source"]) == microphone
                    for row in json.loads(result.stdout)
                )

            assert not input_test_open(), "Opening input details must not start capture"
            click(window, 647, 359, env)
            await_result(input_test_open, "explicit input capture")
            assert all(row["name"] != "Sound level meter" for row in read_status(env)["recording"]), (
                "Internal meters must stay out of recording streams"
            )
            time.sleep(0.4)
            snapshot(window, "input.png", env)
            command("xdotool", "key", "Escape", env=env)
            await_result(lambda: not input_test_open(), "input capture to stop on leaving details")

            hotplug = sink(env, "sound_usb", "USB")
            await_result(lambda: find(read_status(env), "output", "sound_usb"), "new output to appear")
            command("pactl", "unload-module", hotplug, env=env)
            await_result(lambda: not find(read_status(env), "output", "sound_usb"), "output removed")
            command("xdotool", "key", "ctrl+w", env=env)
            assert ui.wait(4) == 0, (root / "mixer.log").read_text()

        assert playback.poll() is None, (root / "playback.log").read_text()
        dpi_test(root, env)
        if os.environ.get("SOUND_TEST_LAUNCH"):
            launch_test(env, root, os.environ["SOUND_TEST_LAUNCH"])
        if backend:
            eq_test(env, root, speakers_module, stream["id"], tone)
            levels = eq_status(env, "output", "sound_speakers")["bands"]
            audio_session.close()
            server(stack, root, env)
            command(BINARY, "eq", "restore", env=env)
            sink(env, "sound_speakers", "Speakers")
            restored = eq_status(env, "output", "sound_speakers")
            assert restored["running"] and restored["bands"] == levels, restored
            eq(env, "output", "sound_speakers", "off")
        else:
            assert command(BINARY, "eq", "output", "@default", "on", env=env, check=False).returncode == 1
        print(f"Sound verified with {state['server']}")


if __name__ == "__main__":
    main()
