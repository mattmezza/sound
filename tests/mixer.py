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
    socket.parent.mkdir()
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
    if os.environ.get("SOUND_TEST_BACKEND") != "pipewire" and shutil.which("pulseaudio"):
        stack.enter_context(process(
            ["pulseaudio", "-n", "--daemonize=no", "--use-pid-file=no",
             "--exit-idle-time=-1", "--log-target=stderr",
             "--load", f"module-native-protocol-unix socket={socket} auth-anonymous=1"],
            env, root / "server.log",
        ))
    else:
        config = root / "config" / "wireplumber" / "wireplumber.conf.d"
        config.mkdir(parents=True)
        (config / "00-sound-test.conf").write_text(
            "wireplumber.profiles = { main = { hardware.audio = disabled "
            "hardware.bluetooth = disabled hardware.video-capture = disabled } }\n"
        )
        stack.enter_context(process(["pipewire"], env, root / "pipewire.log"))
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


def sink(env, name, label):
    return command(
        "pactl", "load-module", "module-null-sink", f"sink_name={name}",
        f'sink_properties=device.description="{label}"', env=env,
    ).stdout.strip()


def make_tone(path):
    with wave.open(str(path), "wb") as file:
        file.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
        tone = [int(12000 * math.sin(2 * math.pi * 440 * i / 16000)) for i in range(16000)]
        file.writeframes(struct.pack("<16000h", *tone) * 25)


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


def main():
    with tempfile.TemporaryDirectory(prefix="sound-check-") as directory, contextlib.ExitStack() as stack:
        root = Path(directory)
        env = os.environ.copy()
        server(stack, root, env)
        settings = Path(env["XDG_CONFIG_HOME"]) / "sound"
        settings.mkdir(parents=True)
        (settings / "config.ini").write_text("[audio]\nshow_virtual = true\n")
        sink(env, "sound_speakers", "Speakers")
        sink(env, "sound_headphones", "Headphones")
        command("pactl", "set-default-sink", "sound_speakers", env=env)
        command(
            "pactl", "load-module", "module-remap-source", "master=sound_speakers.monitor",
            "source_name=sound_microphone", "source_properties=device.description=Microphone", env=env,
        )
        await_result(lambda: find(read_status(env), "input", "sound_microphone"), "virtual microphone")
        command("pactl", "set-default-source", "sound_microphone", env=env)
        state = read_status(env)
        assert state["schema_version"] == 1
        assert state["default_output"] == "sound_speakers", state
        assert state["default_input"] == "sound_microphone", state
        assert len(state["output"]) == 2, state
        assert command(BINARY, "--print-config").stdout.startswith("# Sound")
        assert command(BINARY, "output", "@default", "volume", "140%", env=env, check=False).returncode != 0

        command(BINARY, "output", "@default", "volume", "42%", env=env)
        assert abs(find(read_status(env), "output", "sound_speakers")["volume_percent"] - 42) < 1
        command(BINARY, "output", "@default", "mute", "on", env=env)
        assert find(read_status(env), "output", "sound_speakers")["muted"]
        command(BINARY, "output", "@default", "mute", "off", env=env)
        command(BINARY, "output", "@default", "balance", "-40", env=env)
        assert abs(find(read_status(env), "output", "sound_speakers")["balance"] + 40) < 1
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
            lambda: next(iter(read_status(env)["playback"]), None), "playback stream"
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
            window = await_result(lambda: select_window(env), "Sound X11 window")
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
        print(f"Sound verified with {state['server']}")


if __name__ == "__main__":
    main()
