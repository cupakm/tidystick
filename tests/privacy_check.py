# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs one session of the window (privacy_session) on a mounted FAT32 image (UDisks, no root), in a network
namespace with no interface, under strace and in a home of its own, and judges what it did: the checks behind the
manual's Privacy section.

Each check names the manual statement it backs (help/en/index.html cites these names):
  no_connection      no socket or address of the internet, no connect or message but to the test's sound server
                     and the probe
  no_other_files     nothing written outside the stick, the settings file, the conversion folder and the temporary
                     folder; the temporary folder empty at the end; no log file
  CONVERSION_CACHE   the session converts a song: its copy waits in ~/.cache/tidystick, gone at the end
  reads_no_search    nothing is opened or listed but the stick, the folder the session adds from, the settings, the
                     conversion folder, the system libraries' caches and the system's own files (SYSTEM_PLACES); a folder
                     in the home and a second stick, plugged in and not chosen, are never opened, listed or looked at
  known_settings     checked by privacy_session itself (the settings file holds the known keys only)

Exit status 77: no strace, unshare or ip, no user and network namespace, or no mount possible here."""
import contextlib
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

from images import (
    FORMATS,
    Mounted,
    SkippedTest,
    check_image,
    make_image,
    run_test,
    scratch_folder,
)
from silent_audio import PIPEWIRE_VARIABLE, program_environment, silent_sound

# Below the time ctest allows the whole test (CMakeLists.txt), so that a hung session is named here.
TIME_LIMIT_SECONDS = 90
FAULTS_SHOWN = 40
TOOLS = ("strace", "unshare", "ip", "ffmpeg")
# How long a killed session's group may take to be gone before the stick is unmounted.
KILL_WAIT_SECONDS = 10
KILL_POLL_SECONDS = 0.05
# How much of the end of a hung session's output and of its strace log is shown.
TAIL_LINES = 40
# The system calls a thread most often waits in (x86-64 numbers, asm/unistd_64.h), by name in the report.
WAITING_CALLS = {0: "read", 1: "write", 7: "poll", 23: "select", 35: "nanosleep", 43: "accept", 45: "recvfrom",
                 47: "recvmsg", 61: "wait4", 165: "mount", 166: "umount2", 202: "futex", 230: "clock_nanosleep",
                 232: "epoll_wait", 270: "pselect6", 271: "ppoll", 281: "epoll_pwait"}
# The one file the program keeps, below the config folder.
SETTINGS_FOLDER = "tidystick"
SETTINGS_FILE = "tidystick.conf"
# What Qt's settings write beside the file while saving: a lock file and a temporary file in the same folder.
SETTINGS_SIBLING_PREFIX = SETTINGS_FILE
# A file that has no name yet (O_TMPFILE), as strace shows its descriptor; the call that names it is judged by the name.
UNNAMED_FILE = re.compile(r"#\d+")
# Where converted songs wait for the write, below the home; removed when the write ends.
CONVERSION_CACHE = ".cache/tidystick"
DECOY_FOLDER = "Documents"
DECOY_FILES = ("secret-song.mp3", "diary.txt")
# A folder of the sandbox the session plugs in as a second stick and never chooses (tests/privacy_session.cpp).
OTHER_STICK = "other-stick"
# The file the session adds from outside the stick, and what the stick holds at the end (the session's own files
# are in tests/privacy_session.cpp).
ADDED_FILE = "added.txt"
# The song of the computer the session adds and converts (tests/privacy_session.cpp).
ADDED_SONG = "computer.flac"
CONVERTED_SONG = "computer.mp3"
STICK_AT_THE_END = sorted([ADDED_FILE, CONVERTED_SONG, "notes.txt", "song.mp3"])
# The session connects to this path of the sandbox (nothing listens there): the one connect the log must show,
# so that a log with no connect cannot pass as a traced one.
PROBE_SOCKET = "connect-probe.sock"
# Opening for writing: the flags strace prints.
WRITE_FLAGS = ("O_WRONLY", "O_RDWR", "O_CREAT", "O_TRUNC", "O_APPEND")
# What the system's own libraries keep in the home of whoever runs them: the graphics driver's shader caches (Mesa,
# probed by the multimedia plugin) and the sound server's cookie. Not Tidystick's: it puts nothing there.
LIBRARY_CACHES = (".cache/mesa_shader_cache", ".cache/radv_builtin_shaders", ".config/pulse")
# The sound server's own folder in the runtime folder, made by its client library.
RUNTIME_LIBRARY_FOLDER = re.compile(r"/run/user/\d+/pulse(/.*)?")
# The name service cache's socket, which the C library tries when it looks up the user: let through only when the
# connect fails, as nothing is there then. A daemon that answers would also look up names of the internet.
NAME_SERVICE_CACHE = ("/var/run/nscd/socket", "/run/nscd/socket")
# The calls that reach a local socket by its path.
SENDING_CALLS = ("connect", "sendto", "sendmsg", "sendmmsg")
LOCAL_SOCKET = re.compile(r'sa_family=AF_UNIX, sun_path=@?"((?:[^"\\]|\\.)*)"')
OPENING_CALLS = ("open", "openat", "openat2", "creat")
# Where the system's libraries look in the home for settings and caches of their own that are not there (fontconfig,
# Vulkan, Mesa, the sound client): let through only when the open fails.
LIBRARY_LOOKUPS = (".cache/fontconfig", ".fontconfig", ".config/vulkan", ".local/share/vulkan", ".drirc", ".pulse",
                   ".pulse-cookie")
# What a process opens for writing that is no file of anyone's: devices (the terminal and its pseudo-terminals, no
# serial port), the kernel's views and the sound client's shared memory (memory-backed, gone at the next boot).
HARMLESS_FILES = re.compile(r"/dev/(null|tty|pts/\d+|udmabuf|nvidia[\w-]*(/.*)?|shm/pulse-shm-\d+)")
HARMLESS_FOLDERS = ("/proc", "/dev/dri", "/dev/snd")
# The variable that names a coverage build's raw profile files.
COVERAGE_PROFILES = "LLVM_PROFILE_FILE"
PROFILE_ENDING = ".profraw"
# What the descriptor of memory shared without a file is called.
SHARED_MEMORY = "/memfd:"
FOLDER_MAKERS = ("mkdir", "mkdirat")
# Where any program of the system reads: its programs, libraries, fonts and settings, the kernel's views and the crypto
# policy, none of them a person's files. Taken from the log of a session with the distribution's Qt; a Qt in a place of
# its own is told as a fault until its folder is added. Not here: /home, /run/media, /mnt, /tmp, /root.
SYSTEM_PLACES = ("/usr", "/etc", "/lib", "/lib64", "/bin", "/sbin", "/proc", "/sys", "/dev/dri", "/dev/shm", "/dev/snd",
                 "/var/cache/fontconfig", "/var/lib/crypto-config", "/var/lib/dbus/machine-id")
# The devices that are read, beside HARMLESS_FILES: no disk.
READ_DEVICES = ("/dev/random", "/dev/urandom", "/dev/zero")
# The variables that lead to a desktop, whose display the platform plugin would open though it draws offscreen, and to
# the sanitizer's suppressions, a file of the checkout.
HOST_VARIABLES = ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XAUTHORITY", "LSAN_OPTIONS")
# LeakSanitizer (a sanitizer build) cannot work under strace, both being the process's one tracer.
SANITIZER_OPTIONS = "ASAN_OPTIONS"
NO_LEAK_CHECK = "detect_leaks=0"
# Calls that make or change a file, by the paths they name; those of TWO_PATHS name two.
TWO_PATHS = ("rename", "renameat", "renameat2", "link", "linkat")
CHANGING_CALLS = (
    *TWO_PATHS, "mkdir", "mkdirat", "unlink", "unlinkat", "symlink", "symlinkat", "truncate", "creat", "rmdir", "mknod",
    "mknodat", "chmod", "fchmodat", "fchmodat2", "chown", "lchown", "fchownat", "utime", "utimes", "futimesat", "utimensat",
    "setxattr", "lsetxattr", "setxattrat", "removexattr", "lremovexattr", "removexattrat",
)
# Calls that change a file by its descriptor alone, which may have been opened for reading.
CHANGING_BY_DESCRIPTOR = ("fchmod", "fchown", "ftruncate", "fallocate", "fsetxattr", "fremovexattr")
# Traced: every call that names a file, the network, the listing of a folder and the changes by descriptor.
TRACED = ",".join(("%file", "%network", "getdents64", *CHANGING_BY_DESCRIPTOR))
QUOTED = re.compile(r'"((?:[^"\\]|\\.)*)"')
# With -y strace prints the folder of a descriptor: openat(5</home/x>, "index", ...), openat(AT_FDCWD</cwd>, "x", ...).
# The digit of a name (AF_INET6, "2606::1") is no descriptor.
FOLDER_AND_NAME = re.compile(r"(?<!\w)(?:AT_FDCWD|\d+)(?:<([^>]*)>(?:\(deleted\))?)?, \"((?:[^\"\\]|\\.)*)\"")
# The file of a call's first argument, a descriptor; and of the descriptor an opening call returned, its links resolved.
FILE_OF_DESCRIPTOR = re.compile(r"^\w+\(\d+<([^>]*)>")
FILE_OPENED = re.compile(r"= \d+<([^>]*)>(?:\(deleted\))?$")
CONNECT = re.compile(r"\bconnect\(\d+(?:<[^>]*>)?, \{sa_family=(\w+)(?:, sun_path=(?:@)?\"([^\"]*)\")?")
ADDRESS_OF_THE_NET = re.compile(r"sa_family=AF_INET6?\b")
SOCKET_OF_THE_NET = re.compile(r"\bsocket\(AF_INET6?\b")
LISTED_FOLDER = re.compile(r"^getdents64\(\d+<([^>]*)>")
UNFINISHED = re.compile(r"^(?P<pid>\d+) (?P<begin>.*?) ?<unfinished \.\.\.>$")
RESUMED = re.compile(r"^(?P<pid>\d+) <\.\.\. \w+ resumed>(?P<rest>.*)$")


def sandbox_environment(root, sound):
    home = root / "home"
    environment = program_environment(sound)
    environment.update(
        HOME=str(home),
        XDG_CONFIG_HOME=str(home / ".config"),
        XDG_CACHE_HOME=str(home / ".cache"),
        XDG_DATA_HOME=str(home / ".local" / "share"),
        XDG_STATE_HOME=str(home / ".local" / "state"),
        TMPDIR=str(root / "tmp"),
        # The system's own, as the host's name folders of the real home.
        XDG_CONFIG_DIRS="/etc/xdg",
        XDG_DATA_DIRS="/usr/local/share:/usr/share",
        QT_QPA_PLATFORM="offscreen",
    )
    for variable in HOST_VARIABLES:
        environment.pop(variable, None)
    environment[SANITIZER_OPTIONS] = ":".join(filter(None, (environment.get(SANITIZER_OPTIONS), NO_LEAK_CHECK)))
    # The preview plays on the test's own sound server (tests/silent_audio.py), never on the computer's devices.
    # The session's language is English whatever the host's.
    environment.update(LC_ALL="C.UTF-8", LANGUAGE="en")
    return environment


def make_sandbox(root):
    for folder in ("home", "tmp", "from", "cwd"):
        (root / folder).mkdir()
    for decoy in (root / "home" / DECOY_FOLDER, root / OTHER_STICK):
        decoy.mkdir()
        for name in DECOY_FILES:
            (decoy / name).write_text("private")
    (root / "from" / ADDED_FILE).write_text("added by the session")
    shutil.copy(Path(__file__).resolve().parent / "audio" / "song.flac", root / "from" / ADDED_SONG)


def check_namespace():
    probe = subprocess.run(["unshare", "-rn", "ip", "-o", "link", "show"], check=False, capture_output=True, text=True)
    if probe.returncode != 0:
        raise SkippedTest("no user and network namespace here: " + probe.stderr.strip())
    # No interface but the loopback, and that one down: nothing could leave the computer.
    interfaces = [line.split()[1].rstrip(":") for line in probe.stdout.splitlines()]
    assert interfaces == ["lo"], interfaces
    assert "state DOWN" in probe.stdout, probe.stdout


def joined(log):
    """The log with each call that another thread interrupted made whole again: its first half (`<unfinished ...>`)
    and its second (`<... openat resumed>`) of one process are one line; a call that never resumed (its thread ended
    with the process) stays as its first half, which names the paths and the address."""
    lines = []
    begun = {}
    for line in log:
        started = UNFINISHED.match(line)
        resumed = RESUMED.match(line)
        if started:
            if started.group("pid") in begun:
                lines.append(f'{started.group("pid")} {begun[started.group("pid")]}')
            begun[started.group("pid")] = started.group("begin")
        elif resumed and resumed.group("pid") in begun:
            lines.append(f'{resumed.group("pid")} {begun.pop(resumed.group("pid"))}{resumed.group("rest")}')
        else:
            lines.append(line)
    lines.extend(f"{pid} {begin}" for pid, begin in begun.items())
    return lines


def unescaped(text):
    """A name as it is: strace prints each byte that is no ASCII as an escape (\\304\\215)."""
    return text.encode().decode("unicode_escape").encode("latin-1").decode(errors="surrogateescape")


def held_file(descriptor):
    """The file strace shows for a descriptor, in a list; none for a socket, a pipe and shared memory, which have no path."""
    is_file = descriptor is not None and descriptor.group(1).startswith("/") and not descriptor.group(1).startswith(SHARED_MEMORY)
    return [Path(unescaped(descriptor.group(1)))] if is_file else []


def named_paths(line, cwd):
    """The paths a call names, each made absolute from the folder strace shows for its descriptor (the working
    folder for a plain name); for a call that names none, the file of its descriptor."""
    call = line.split("(", 1)[0]
    pairs = [] if call in CHANGING_BY_DESCRIPTOR else FOLDER_AND_NAME.findall(line)
    if pairs:
        return [Path(unescaped(folder or str(cwd)), unescaped(name)) for folder, name in pairs]
    names = [] if call in CHANGING_BY_DESCRIPTOR else QUOTED.findall(line)[:2]
    if not names:
        # utimensat(21</x>, NULL, ...), fchmod(21</x>, ...).
        return held_file(FILE_OF_DESCRIPTOR.match(line))
    # symlink("target", "link") makes the second only.
    return [Path(cwd, unescaped(name)) for name in (names[-1:] if call == "symlink" else names)]


def within(path, folder):
    return path == Path(folder) or Path(folder) in path.parents


def opened_for_writing(call, line):
    return call in OPENING_CALLS and any(flag in line for flag in WRITE_FLAGS)


def judge(log, root, stick, sound_runtime, test_folders=()):
    """The faults found in the strace log, each as a sentence; `sound_runtime` is the test sound server's folder,
    `test_folders` are those of the session's program and files."""
    faults = []
    # strace -y prints the folders of descriptors with their links resolved.
    root = root.resolve()
    cwd = root / "cwd"
    stick = str(Path(stick).resolve())
    home = root / "home"
    config = home / ".config" / SETTINGS_FOLDER
    decoys = [str(home / DECOY_FOLDER), str(root / OTHER_STICK)]
    may_look = [home / name for name in LIBRARY_LOOKUPS]
    probe = root / "from" / PROBE_SOCKET
    # A coverage build's counts, where its instrumentation writes them (LLVM_PROFILE_FILE, absolute; a relative
    # one from a hand run is taken from the sandbox's working folder, root/cwd): no part of a program built for users. Only the profile
    # files in that folder, and a mkdir of it or a folder above it, as the first instrumented process makes them.
    profiles = (cwd / os.environ[COVERAGE_PROFILES]).parent.resolve() if os.environ.get(COVERAGE_PROFILES) else None
    # What the session has to do with: the stick, the folder it adds from, its settings and caches, its temporary and
    # working folders, the test's own. The home itself and the sandbox's root are none of them.
    own = [Path(stick), root / "from", root / "tmp", cwd, config, home / CONVERSION_CACHE,
           *(home / folder for folder in LIBRARY_CACHES), Path(sound_runtime).resolve(),
           *(Path(folder).resolve() for folder in test_folders)]
    may_open = [*own, *map(Path, SYSTEM_PLACES)]
    may_list = [*may_open, home / ".cache"]
    allowed_folders = [Path(stick), config, home / CONVERSION_CACHE, root / "tmp",
                       *(home / folder for folder in LIBRARY_CACHES), *map(Path, HARMLESS_FOLDERS)]
    # The folders that hold the settings are made on the way.
    folders_of_the_home = {home / ".config", home / ".cache"}

    def is_profile(path):
        return profiles is not None and path.parent.resolve() == profiles and path.suffix == PROFILE_ENDING

    def is_harmless(path):
        return HARMLESS_FILES.fullmatch(str(path)) or RUNTIME_LIBRARY_FOLDER.fullmatch(str(path)) or is_profile(path)

    for entry in log:
        # Every line of a traced process starts with its process number.
        line = entry.split(" ", 1)[-1]
        call = line.split("(", 1)[0]
        failed = re.search(r"= -1 [A-Z]+", line) is not None
        paths = named_paths(line, cwd)
        # The network. A connect to anything but a local socket, and any socket or address of the internet.
        for family, _ in CONNECT.findall(line):
            if family != "AF_UNIX":
                faults.append(f"no_connection: connect to {family}: {line.strip()}")
        if call in SENDING_CALLS:
            for name in LOCAL_SOCKET.findall(line):
                socket_path = Path(unescaped(name))
                if not (socket_path == probe or within(socket_path, sound_runtime)
                        or (failed and str(socket_path) in NAME_SERVICE_CACHE)):
                    faults.append(f"no_connection: a local socket that is not the test's: {line.strip()}")
        # Read: what the session has to do with and the system's own files, by the name asked for and by the file it led
        # to. A failed open counts too: the file is not there, and would be read where it is.
        if call in OPENING_CALLS:
            for path in sorted({*paths[:1], *held_file(FILE_OPENED.search(line))}):
                allowed = may_open + (may_look if failed else [])
                if not (any(within(path, folder) for folder in allowed) or str(path) in READ_DEVICES or is_harmless(path)):
                    what = "a file of the home" if within(path, home) else "a file that is none of the session's or the system's"
                    faults.append(f"reads_no_search: {what} was opened: {path}")
        if ADDRESS_OF_THE_NET.search(line) or SOCKET_OF_THE_NET.search(line):
            faults.append(f"no_connection: an internet socket or address: {line.strip()}")
        # Files written: opened for writing, or changed by a call that makes or changes one; a call that failed wrote nothing.
        if not failed and (opened_for_writing(call, line) or call in CHANGING_CALLS or call in CHANGING_BY_DESCRIPTOR):
            for path in paths[: 2 if call in TWO_PATHS else 1]:
                allowed = (
                    any(within(path, folder) for folder in allowed_folders)
                    or path in folders_of_the_home
                    or is_harmless(path)
                    or (profiles is not None and call in FOLDER_MAKERS and path.resolve() in (profiles, *profiles.parents))
                )
                if not allowed:
                    faults.append(f"no_other_files: written outside the stick, the settings and the temporary folder: {path}")
                unnamed = call in CHANGING_BY_DESCRIPTOR and UNNAMED_FILE.fullmatch(path.name)
                if within(path, config) and path != config and not unnamed \
                        and not path.name.startswith(SETTINGS_SIBLING_PREFIX):
                    faults.append(f"no_other_files: a file of its own in the settings folder: {path}")
        # Never searched: a listing of the home, of another stick or the folder the sticks are in, of any folder the
        # program has no business in.
        listed = LISTED_FOLDER.match(line)
        if listed:
            folder = Path(unescaped(listed.group(1)))
            if not any(within(folder, allowed) for allowed in may_list):
                faults.append(f"reads_no_search: {folder} was listed: {line.strip()}")
        # Never looked at: the decoys, by their name, by a descriptor of one or by a name below it.
        for decoy in decoys:
            if decoy in line or any(within(path, decoy) for path in paths):
                faults.append(f"reads_no_search: the folder {decoy} was touched: {line.strip()}")
    return faults


def left_behind(root, stick):
    """What the session left in its sandbox beyond the settings file and the stick's files."""
    faults = []
    kept = sorted(path.relative_to(root / "home").as_posix() for path in (root / "home").rglob("*") if path.is_file())
    kept = [name for name in kept if not name.startswith(LIBRARY_CACHES)]
    decoys = sorted(f"{DECOY_FOLDER}/{name}" for name in DECOY_FILES)
    expected = sorted([*decoys, f".config/{SETTINGS_FOLDER}/{SETTINGS_FILE}"])
    if kept != expected:
        faults.append(f"no_other_files: the home holds {kept}, expected {expected}")
    for folder in ("tmp", "cwd"):
        faults.extend(f"no_other_files: left in the {folder} folder: {path.name}" for path in (root / folder).iterdir())
    if (root / "home" / CONVERSION_CACHE).exists():
        faults.append(f"CONVERSION_CACHE: {CONVERSION_CACHE} is left: {sorted(p.name for p in (root / 'home' / CONVERSION_CACHE).rglob('*'))}")
    held = sorted(path.name for path in Path(stick).iterdir())
    if held != STICK_AT_THE_END:
        faults.append(f"no_other_files: the stick holds {held}")
    return faults


def kill_group(leader):
    """Kills the process group of a started process and waits until none of it is left (strace's child may still
    be closing the stick)."""
    group = leader.pid
    with contextlib.suppress(ProcessLookupError):
        os.killpg(group, signal.SIGKILL)
    leader.wait()
    deadline = time.monotonic() + KILL_WAIT_SECONDS
    while time.monotonic() < deadline:
        try:
            os.killpg(group, 0)
        except ProcessLookupError:
            return
        time.sleep(KILL_POLL_SECONDS)


def waiting_threads(group):
    """Each thread of each process of the group, with its state and what it waits in: the kernel function and the
    system call."""
    threads = []
    for process in Path("/proc").glob("[0-9]*"):
        try:
            if os.getpgid(int(process.name)) != group:
                continue
            tasks = sorted((process / "task").iterdir(), key=lambda task: int(task.name))
        except OSError:
            continue
        for task in tasks:
            try:
                status = (task / "stat").read_text()
                wchan = (task / "wchan").read_text()
            except OSError:
                continue
            name = status[status.index("(") + 1 : status.rindex(")")]
            state = status[status.rindex(")") + 2]
            try:
                number = (task / "syscall").read_text().split()[0]
            except OSError:
                number = "unreadable"
            if number.isdigit():
                number = WAITING_CALLS.get(int(number), number)
            threads.append(f"{process.name}/{task.name} {name}: state {state}, in {wchan}, system call {number}")
    return threads


def tail(text):
    return "\n".join(text.splitlines()[-TAIL_LINES:]) or "(nothing)"


def hung_report(threads, out, err, log):
    """What is left to read of a session that did not end."""
    parts = [f"the session did not end in {TIME_LIMIT_SECONDS} s", "--- its threads ---", "\n".join(threads) or "(none)"]
    for title, text in (("output", out), ("errors", err), ("strace log", log)):
        parts.extend((f"--- the end of its {title} ---", tail(text)))
    return "\n".join(parts)


def run(session):
    missing = [tool for tool in TOOLS if shutil.which(tool) is None]
    if missing:
        raise SkippedTest(f"not installed: {', '.join(missing)}")
    check_namespace()
    with scratch_folder(*TOOLS) as scratch, silent_sound() as sound:
        root = Path(scratch)
        make_sandbox(root)
        image = make_image(root / "stick.img", FORMATS["fat32"])
        with Mounted(image) as stick:
            run_session(session, root, str(stick), sound)
        check_image("fat32", image)


def run_session(session, root, stick, sound):
    log_file = root / "strace.log"
    probe = root / "from" / PROBE_SOCKET
    command = [
        "unshare", "-rn", "strace", "-f", "-qq", "-y", "-s", "256", "-e", f"trace={TRACED}", "-o", str(log_file),
        session, stick, str(root / "from"), str(probe),
    ]
    # Its own process group: a hung session is killed whole, so that it holds nothing of the stick open when the
    # image is unmounted.
    with subprocess.Popen(command, env=sandbox_environment(root, sound), cwd=root / "cwd", stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, start_new_session=True) as session_process:
        try:
            out, err = session_process.communicate(timeout=TIME_LIMIT_SECONDS)
        except subprocess.TimeoutExpired as hung:
            # Looked at while it still hangs, and read before the scratch folder goes.
            threads = waiting_threads(session_process.pid)
            kill_group(session_process)
            out, err = session_process.communicate()
            log = log_file.read_text(errors="replace") if log_file.exists() else ""
            raise AssertionError(hung_report(threads, out, err, log)) from hung
        except BaseException:
            # A signal or Ctrl-C: the session must not outlive the test with the stick open.
            kill_group(session_process)
            raise
    print(out, end="")
    print(err, end="", file=sys.stderr)
    assert session_process.returncode == 0, f"the session failed ({session_process.returncode})"
    if os.environ.get("PRIVACY_KEEP_LOG"):
        shutil.copy(log_file, os.environ["PRIVACY_KEEP_LOG"])
    log = joined(log_file.read_text(errors="replace").splitlines())
    test_folders = (Path(session).resolve().parent, Path(__file__).resolve().parent)
    # The log must show the session at work and the network traced, or an empty log would pass every check.
    assert any("song.flac" in line for line in log), "no trace of the session in the strace log"
    assert any(PROBE_SOCKET in line and "connect(" in line for line in log), "the session's probe connect is not in the log"
    # The conversion ran inside the trace: ffmpeg was started and wrote its copy into the conversion folder.
    assert any(CONVERSION_CACHE in line and "mkdir" in line for line in log), "CONVERSION_CACHE: no conversion folder made"
    assert any("execve(" in line and "ffmpeg" in line for line in log), "CONVERSION_CACHE: ffmpeg is not in the strace log"
    faults = judge(log, root, stick, sound[PIPEWIRE_VARIABLE], test_folders) + left_behind(root, stick)
    for fault in faults[:FAULTS_SHOWN]:
        print(fault, file=sys.stderr)
    assert not faults, f"{len(faults)} faults"


def main(arguments):
    if len(arguments) != 1:
        print("usage: privacy_check.py PRIVACY_SESSION", file=sys.stderr)
        return 2
    try:
        return run_test(run, arguments[0])
    except AssertionError as fault:
        print("FAIL:", fault, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
