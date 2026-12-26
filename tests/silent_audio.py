# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""A sound server of the test's own, for the tests that play audio (the window's preview bar).

A test never plays through the computer's sound devices, and never depends on their state. Its sound server is a
PipeWire (with its PulseAudio protocol, which Qt Multimedia 6.8 speaks; 6.10 speaks PipeWire's own) and a WirePlumber,
both in a runtime folder of their own, with one output that plays nothing: a null sink that consumes samples in real
time. Its monitor gives back what reached it, so that a test can listen (tests/sound_monitor.h records it with pw-cat).
No sound card, no desktop session and no D-Bus are involved, and nothing is loaded into or changed in the user's own
sound server.

`with silent_sound() as environment:` starts the servers and gives the variables a test program is started with; the
servers end with the block. Without them a program has no way to a sound server but the user's own, and the tests
refuse to run (tests/sound_monitor.h, `on_the_test_server`). SkippedTest when pipewire, wireplumber or their command
line tools are not installed. To look at it by hand: `silent_audio.py [SECONDS]` starts the servers, prints the
variables and waits."""
import contextlib
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from images import SkippedTest

TOOLS = ("pipewire", "wireplumber", "pw-metadata", "pw-cat")
FOLDER_PREFIX = "tidystick-sound-"
# The null sink's name; the test programs read it from the environment and record its monitor with pw-cat.
SINK_NAME = "silent"
# What a program started for the test gets (tests/sound_monitor.h reads the last one).
PULSE_VARIABLE = "PULSE_SERVER"
PIPEWIRE_VARIABLE = "PIPEWIRE_RUNTIME_DIR"
SINK_VARIABLE = "TIDYSTICK_TEST_SOUND_SINK"
# The servers end by themselves after this, so that a harness killed outright leaves none running.
LIFETIME_SECONDS = 1800
# Each of the two waits; both together stay below the shortest time ctest gives a test that starts them.
START_SECONDS = 10
POLL_SECONDS = 0.1
# How long a hand run (`silent_audio.py` without an argument) keeps the servers.
HAND_RUN_SECONDS = 60
STOP_SECONDS = 5
LOG_LINES_SHOWN = 20
# What a client takes from the environment as the way to a server of the host's own; the programs of a test start
# without these, so that nothing but the test's server is in reach.
HOST_SOUND_VARIABLES = ("PIPEWIRE_REMOTE", "PIPEWIRE_CORE", "PIPEWIRE_NODE", "PIPEWIRE_RUNTIME_DIR", "PULSE_SERVER",
                        "PULSE_SINK", "PULSE_SOURCE", "PULSE_RUNTIME_PATH", "PULSE_CLIENTCONFIG", "PULSE_COOKIE")
# PipeWire's configuration: no devices and no session bus; the PulseAudio protocol in the same process, the null sink
# as the one output, a driver for the graph's clock, and the native access module (without it a client waits for ever).
# WirePlumber (profile `policy`: no hardware, no Bluetooth, no cameras) links the streams to the sink.
PIPEWIRE_CONFIG = f"""\
context.properties = {{
    core.daemon = true
    core.name = pipewire-0
    support.dbus = false
}}
context.spa-libs = {{
    audio.convert.* = audioconvert/libspa-audioconvert
    support.* = support/libspa-support
}}
context.modules = [
    {{ name = libpipewire-module-protocol-native }}
    {{ name = libpipewire-module-metadata }}
    {{ name = libpipewire-module-spa-node-factory }}
    {{ name = libpipewire-module-client-node }}
    {{ name = libpipewire-module-adapter }}
    {{ name = libpipewire-module-link-factory }}
    {{ name = libpipewire-module-access args = {{ }} }}
    {{ name = libpipewire-module-protocol-pulse args = {{ server.address = [ "unix:native" ] }} }}
]
context.objects = [
    {{ factory = metadata args = {{ metadata.name = default }} }}
    {{ factory = spa-node-factory args = {{
        factory.name = support.node.driver node.name = Dummy-Driver node.group = pipewire.dummy
        priority.driver = 20000 }} }}
    {{ factory = adapter args = {{
        factory.name = support.null-audio-sink node.name = {SINK_NAME} media.class = Audio/Sink
        audio.position = [ FL FR ] object.linger = true }} }}
]
"""
DEFAULT_SINK_KEY = "default.audio.sink"


def sweep():
    """Removes the folders a run killed outright left behind, when its process is gone."""
    for folder in Path(tempfile.gettempdir()).glob(FOLDER_PREFIX + "*"):
        found = re.match(FOLDER_PREFIX + r"(\d+)-", folder.name)
        if found and not Path("/proc", found.group(1)).exists():
            shutil.rmtree(folder, ignore_errors=True)


def server_environment(folder):
    """What the servers start with: a home and runtime folder of their own, no session or system bus."""
    return {
        "PATH": os.environ.get("PATH", ""),
        "HOME": str(folder / "home"),
        "XDG_RUNTIME_DIR": str(folder / "run"),
        "XDG_CONFIG_HOME": str(folder / "home/config"),
        "XDG_STATE_HOME": str(folder / "home/state"),
        "XDG_CACHE_HOME": str(folder / "home/cache"),
    }


def start(command, folder, name):
    with (folder / f"{name}.log").open("w") as log:
        return subprocess.Popen(["timeout", str(LIFETIME_SECONDS), *command], env=server_environment(folder),
                                stdout=log, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                start_new_session=True)


def stop(process):
    with contextlib.suppress(ProcessLookupError):
        os.killpg(process.pid, signal.SIGTERM)
    try:
        process.wait(STOP_SECONDS)
    except subprocess.TimeoutExpired:
        with contextlib.suppress(ProcessLookupError):
            os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def program_environment(sound, base=None):
    """The environment a test program starts with: the host's, without its ways to a sound server, and the test's."""
    kept = {key: value for key, value in (os.environ if base is None else base).items() if key not in HOST_SOUND_VARIABLES}
    return {**kept, **sound}


def wait_for(condition, what, folder, servers):
    deadline = time.monotonic() + START_SECONDS
    while time.monotonic() < deadline:
        if condition():
            return
        # A server that has ended will not come up: the wait ends at once.
        if any(server.poll() is not None for server in servers):
            break
        time.sleep(POLL_SECONDS)
    logs = "\n".join(f"{log.name}: " + " | ".join(log.read_text().splitlines()[-LOG_LINES_SHOWN:])
                     for log in sorted(folder.glob("*.log")))
    raise RuntimeError(f"the test's sound server has no {what} (waited up to {START_SECONDS} s)\n{logs}")


def has_default_sink(folder):
    answer = subprocess.run(["timeout", str(START_SECONDS), "pw-metadata", "-n", "default"], env=server_environment(folder),
                            capture_output=True, text=True, check=False)
    return DEFAULT_SINK_KEY in answer.stdout and SINK_NAME in answer.stdout


@contextlib.contextmanager
def silent_sound():
    """Starts the test's sound server and yields the environment variables that lead a program to it alone."""
    for tool in TOOLS:
        if not shutil.which(tool):
            raise SkippedTest("no " + tool)
    sweep()
    with tempfile.TemporaryDirectory(prefix=f"{FOLDER_PREFIX}{os.getpid()}-") as name:
        folder = Path(name)
        for part in ("run", "home/config", "home/state", "home/cache"):
            (folder / part).mkdir(parents=True, mode=0o700)
        (folder / "pipewire.conf").write_text(PIPEWIRE_CONFIG)
        servers = []
        try:
            servers.append(start(["pipewire", "-c", str(folder / "pipewire.conf")], folder, "pipewire"))
            socket = folder / "run/pulse/native"
            wait_for(socket.exists, "PulseAudio socket", folder, servers)
            servers.append(start(["wireplumber", "-p", "policy"], folder, "wireplumber"))
            wait_for(lambda: has_default_sink(folder), "default output", folder, servers)
            # Both ways a client has to a server (Qt Multimedia 6.8 speaks the PulseAudio protocol, 6.10 PipeWire's own)
            # lead to this one: a client that finds neither variable would reach the user's server.
            yield {PULSE_VARIABLE: f"unix:{socket}", PIPEWIRE_VARIABLE: str(folder / "run"), SINK_VARIABLE: SINK_NAME}
        finally:
            for server in reversed(servers):
                stop(server)


if __name__ == "__main__":
    with silent_sound() as variables:
        for key, value in variables.items():
            print(f"{key}={value}")
        time.sleep(float(sys.argv[1]) if len(sys.argv) > 1 else HAND_RUN_SECONDS)
