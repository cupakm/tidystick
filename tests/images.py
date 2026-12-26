# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""FAT and exFAT images, mounted through UDisks without root, for the tests that need a real drive."""
import contextlib
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

MOUNTINFO_SPLIT_FIELDS = 2  # the part before " - " and the one after it

SKIPPED = 77
SIGNAL_STATUS = 128
IMAGE_BYTES = 64 * 1024 * 1024
MOUNT_TRIES = 20
# Something of the desktop may hold a fresh mount for a moment: "target is busy".
UNMOUNT_TRIES = 80
NOTHING_TO_UNMOUNT = ("NotMounted", "not a mountable filesystem", "Object does not exist", "UnknownObject",
                      "Error looking up object")
TRY_SECONDS = 0.25
LABEL = "TIDYTEST"
# A directory slot of a FAT folder is 32 bytes (fatgen103).
SLOT_BYTES = 32
# FAT boot-sector fields, as byte offsets from the start of the sector (fatgen103).
BYTES_PER_SECTOR_OFFSET = 11
SECTORS_PER_CLUSTER_OFFSET = 13
RESERVED_SECTORS_OFFSET = 14
FAT_COUNT_OFFSET = 16
ROOT_ENTRIES_OFFSET = 17
FAT16_SECTORS_PER_FAT_OFFSET = 22
FAT32_SECTORS_PER_FAT_OFFSET = 36
ROOT_CLUSTER_OFFSET = 44
# A directory entry's attribute, at its offset inside the slot, a volume label's and a long name's, which holds the label's
# bit too; a deleted slot starts with 0xE5, and one behind the last with 0 (fatgen103).
ENTRY_ATTRIBUTE_OFFSET = 11
VOLUME_LABEL_ATTRIBUTE = 0x08
LONG_NAME_ATTRIBUTE = 0x0F
DELETED_SLOT_MARK = 0xE5
END_MARK = 0
# The plug pass runs when the first pass leaves a hole: a volume label written after the files stays between them.
# The tests that need that get an image whose label is moved behind the first slots, under another name, so that
# they know their image has it. (tests/write_drive_test.cpp holds the same two for its own runs.)
LABEL_BETWEEN_FILES = "TIDYTESTL"
LABEL_SLOT = 5
FORMATS = {
    "fat32": ["mkfs.fat", "-F", "32", "-n", LABEL],
    "exfat": ["mkfs.exfat", "-L", LABEL],
}
# The top folder of a FAT16 drive holds a fixed number of names.
FAT16 = ["mkfs.fat", "-F", "16"]
CHECK = {"fat32": ["fsck.fat", "-n"], "exfat": ["fsck.exfat", "-n"], "fat16": ["fsck.fat", "-n"]}
TOOLS = ("python3", "udisksctl", "mkfs.fat", "mkfs.exfat", "fsck.fat", "fsck.exfat")
SCRATCH_PREFIX = "tidystick-test-"
os.environ["PATH"] += ":/usr/sbin"


class SkippedTest(Exception):
    pass


def udisks(*words):
    return subprocess.run(
        ["udisksctl", *words, "--no-user-interaction"],
        capture_output=True, text=True, check=False, env={**os.environ, "LC_ALL": "C"},
    )


def backing_file(device):
    path = Path("/sys/block") / Path(device).name / "loop/backing_file"
    # The device can go away at any moment.
    with contextlib.suppress(OSError):
        return path.read_text().strip().removesuffix(" (deleted)")
    return ""


def is_mounted(device):
    """Whether the mount table lists the device as the source of a mount."""
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        fields = line.split(" - ", 1)
        if len(fields) == MOUNTINFO_SPLIT_FIELDS and fields[1].split()[1:2] == [device]:
            return True
    return False


def unmount(device):
    """Unmounts for good: a mount left behind keeps what was written in memory, so the image file is stale. Every
    failure is retried, as the desktop (an indexer, a file watcher) may hold a fresh mount for a moment and UDisks may be
    busy with another call. "" when the device is unmounted, else what UDisks last said."""
    said = ""
    for _ in range(UNMOUNT_TRIES):
        answer = udisks("unmount", "-b", device)
        # A device with nothing to unmount (a partitioned image's whole device, one already unmounted) is fine; the
        # mount table has the last word, as "no such object" is also what a restarting UDisks says.
        if (answer.returncode == 0 or any(reason in answer.stderr for reason in NOTHING_TO_UNMOUNT)) \
                and not is_mounted(device):
            return ""
        said = answer.stderr.strip() or "still mounted"
        time.sleep(TRY_SECONDS)
    return said


def detach(device):
    """Unmounts and removes the loop device; raises when a mount stays, as the image would not hold the writes."""
    loop = Path(device).name
    names = [f"/dev/{part.name}" for part in Path("/sys/block", loop).glob(f"{loop}p*")] + [device]
    try:
        failed = {name: said for name in names if (said := unmount(name))}
    finally:
        # The loop device goes only when nothing is mounted on it: a mounted one refuses the delete and stays.
        if not any(is_mounted(name) for name in names):
            udisks("loop-delete", "-b", device)
    if failed:
        raise RuntimeError("; ".join(f"{name} stayed mounted, so its image is stale ({said})"
                                     for name, said in failed.items()))


def sweep():
    """Clears what a run killed outright left behind: our images and their devices, when its process is gone."""
    for scratch in Path(tempfile.gettempdir()).glob(SCRATCH_PREFIX + "*"):
        found = re.match(SCRATCH_PREFIX + r"(\d+)-", scratch.name)
        if not found or Path("/proc", found.group(1)).exists():
            continue
        # A concurrent sweep may have taken the folder between the listing and here.
        try:
            if scratch.stat().st_uid != os.getuid():
                continue
        except OSError:
            continue
        for loop in Path("/sys/block").glob("loop*"):
            if backing_file(loop).startswith(f"{scratch}/"):
                with contextlib.suppress(RuntimeError):
                    detach(f"/dev/{loop.name}")
        # While one is left, the folder leads the next sweep to it. Another sweep that found the same dead
        # folder races us to the removal.
        if not any(backing_file(loop).startswith(f"{scratch}/") for loop in Path("/sys/block").glob("loop*")):
            with contextlib.suppress(OSError):
                shutil.rmtree(scratch)


class Mounted:
    """The image attached to a loop device and mounted, detached again at the end."""

    def __init__(self, image, *options):
        self.image = image
        self.options = options
        self.device = None

    def __enter__(self):
        try:
            return self.mount()
        except BaseException:
            self.__exit__()
            raise

    def mount(self):
        attached = udisks("loop-setup", "-f", str(self.image))
        found = re.search(r"/dev/loop\d+", attached.stdout)
        if not found:
            raise SkippedTest("UDisks sets up no loop device here: " + attached.stderr.strip())
        if backing_file(found.group()) != str(self.image):
            # The device this call set up is ours to remove; left attached, it holds the image's place.
            detach(found.group())
            raise SkippedTest(f"{found.group()} is not our image")
        self.device = found.group()
        for _ in range(MOUNT_TRIES):
            answer = udisks("mount", "-b", self.device, *self.options)
            mounted = re.search(r" at (/.*?)\.?$", answer.stdout.strip())
            if mounted:
                return Path(mounted.group(1))
            time.sleep(TRY_SECONDS)
        raise SkippedTest("UDisks mounts nothing here: " + answer.stderr.strip())

    def __exit__(self, *_):
        if self.device and backing_file(self.device) == str(self.image):
            detach(self.device)


def make_image(path, command):
    with path.open("wb") as file:
        file.truncate(IMAGE_BYTES)
    subprocess.run([*command, path], check=True, capture_output=True)
    return path


def top_folder_start(boot, kind):
    """The offset in a FAT image of the top folder's first slot, from the image's first sector."""
    bytes_per_sector = struct.unpack_from("<H", boot, BYTES_PER_SECTOR_OFFSET)[0]
    reserved = struct.unpack_from("<H", boot, RESERVED_SECTORS_OFFSET)[0]
    fats = boot[FAT_COUNT_OFFSET]
    if kind == "fat16":
        fat_sectors = struct.unpack_from("<H", boot, FAT16_SECTORS_PER_FAT_OFFSET)[0]
        return (reserved + fats * fat_sectors) * bytes_per_sector
    fat_sectors = struct.unpack_from("<I", boot, FAT32_SECTORS_PER_FAT_OFFSET)[0]
    root_cluster = struct.unpack_from("<I", boot, ROOT_CLUSTER_OFFSET)[0]
    cluster_bytes = boot[SECTORS_PER_CLUSTER_OFFSET] * bytes_per_sector
    return (reserved + fats * fat_sectors) * bytes_per_sector + (root_cluster - 2) * cluster_bytes


def is_label(slot):
    attribute = slot[ENTRY_ATTRIBUTE_OFFSET]
    return bool(attribute & VOLUME_LABEL_ATTRIBUTE) and attribute != LONG_NAME_ATTRIBUTE


def scratch_folder(*more_tools):
    """A folder for this run's images, removed at the end of a with block."""
    for tool in (*TOOLS, *more_tools):
        if not shutil.which(tool):
            raise SkippedTest("no " + tool)
    sweep()
    return tempfile.TemporaryDirectory(prefix=f"{SCRATCH_PREFIX}{os.getpid()}-")


def check_image(kind, image):
    subprocess.run([*CHECK[kind], image], check=True, capture_output=True)


def run_test(function, *arguments):
    """The test's exit status. A time limit ends it by SIGTERM; as an exception it still detaches the devices."""
    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, lambda received, _: sys.exit(SIGNAL_STATUS + received))
    try:
        function(*arguments)
    except SkippedTest as reason:
        print("skipped:", reason)
        return SKIPPED
    return 0
