# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs tidystick-sort on mounted FAT32 and exFAT images (UDisks, no root). Exit status 77: no mount possible here."""
import contextlib
import fcntl
import os
import random
import shutil
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

from images import (
    DELETED_SLOT_MARK,
    END_MARK,
    FAT16,
    FORMATS,
    LABEL,
    ROOT_ENTRIES_OFFSET,
    SLOT_BYTES,
    Mounted,
    check_image,
    is_label,
    make_image,
    run_test,
    scratch_folder,
    top_folder_start,
)

FAILED = 1
FILL_BYTES = 1024 * 1024
# More than one cluster of a directory on either format.
TRACKS = 150
REPLACED_TRACKS = TRACKS // 5
# The top folder of a FAT16 drive: entries Windows wrote in lower case, which Linux writes one slot longer.
FAT16_FILES = 300
FAT_SECTOR = 512
# More than the entries of the label's check take.
SLOTS_LOOKED_AT = 64
FAT16_LOWER_CASE_OFFSET, FAT16_LOWER_CASE = 12, 0x18
# Short names, one slot each, in front of the volume label: a hole too short for a long name.
NAMES_BEFORE_LABEL = 4
KILLS = 16
# How often the wait for the work folder to appear looks, and the longest wait of a sort whose length was measured.
POLL_SECONDS = 0.001
SORT_SECONDS = 60
# A file's size tells which file it is: enough sizes that no two names of a folder here get the same one (asserted).
SIZES = 16384
SEED = 1
NAME_LENGTHS = (1, 5, 20, 60)


def order(folder):
    return [entry.name for entry in os.scandir(folder)]


def sort(program, folder, expected=0):
    done = subprocess.run([program, folder], capture_output=True, text=True, check=False)
    assert done.returncode == expected, done
    return done.stdout + done.stderr


def size_of(name):
    return zlib.crc32(name.encode()) % SIZES


def are_told_apart(names):
    return len({size_of(name) for name in names}) == len(names)


def make(path):
    """A file made without opening it: closing one costs 0.1 s on a FAT drive mounted with flush."""
    os.mknod(path)
    os.truncate(path, size_of(path.name))


def are_whole(folder, names):
    return all((folder / name).stat().st_size == size_of(name) for name in names)


def make_shuffled(folder, names, rng):
    assert are_told_apart(names)
    shuffled = list(names)
    rng.shuffle(shuffled)
    for name in shuffled:
        make(folder / name)


def shuffle(folder, names, rng):
    """New places by renames through a folder; a rename within one directory takes the slot it left."""
    aside = folder / "aside"
    aside.mkdir()
    for name in names:
        (folder / name).rename(aside / name)
    for name in rng.sample(names, len(names)):
        (aside / name).rename(folder / name)
    aside.rmdir()


def fill(path):
    """Writes until the drive is full."""
    with path.open("wb", buffering=0) as filler:
        for size in (FILL_BYTES, 1):
            with contextlib.suppress(OSError):
                while True:
                    filler.write(bytes(size))


def check(program, root):
    rng = random.Random(SEED)
    tracks = [f"{i} {'x' * rng.choice(NAME_LENGTHS)}.mp3" for i in range(1, TRACKS + 1)]
    files = [*tracks, "COVER.JPG"]
    wanted = [*files, "sub"]
    for folder in (root, root / "sub"):
        folder.mkdir(exist_ok=True)
        make_shuffled(folder, files, rng)
        for name in rng.sample(files, REPLACED_TRACKS):
            (folder / name).unlink()
            make(folder / name)
        assert order(folder) != wanted
    sort(program, root)
    assert order(root) == wanted, order(root)
    assert order(root / "sub") == files
    assert are_whole(root, files)
    assert are_whole(root / "sub", files)
    assert "changed: 0 of 2" in sort(program, root)
    # The first entry's slot freed: the first work folder lands there, before the second.
    for folder in (root, root / "sub"):
        (folder / tracks[0]).unlink()
        make(folder / tracks[0])
    sort(program, root)
    assert order(root) == wanted
    assert order(root / "sub") == files
    assert are_whole(root / "sub", files)
    check_interrupted(program, root, files, wanted, rng)
    check_refused(program, root, files, wanted, rng)


def check_interrupted(program, root, files, wanted, rng):
    # Files in both work folders and a plug.
    for work, name in (("TIDYSTK1", files[0]), ("TIDYSTK2", files[1])):
        (root / work).mkdir()
        (root / name).rename(root / work / name)
    (root / "TIDYST00").mkdir()
    started = time.monotonic()
    sort(program, root)
    # One sort's measured length: the kill comes anywhere within it after the work folder appears, not a fixed
    # 10 ms after.
    longest_sort_seconds = time.monotonic() - started
    assert order(root) == wanted
    # Killed anywhere.
    halfway = 0
    for _ in range(KILLS):
        shuffle(root, files, rng)
        with subprocess.Popen([program, root], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as running:
            end = time.monotonic() + SORT_SECONDS
            while running.poll() is None and not (root / "TIDYSTK1").exists() and time.monotonic() < end:
                time.sleep(POLL_SECONDS)
            time.sleep(rng.uniform(0, longest_sort_seconds))
            running.kill()
        halfway += (root / "TIDYSTK1").exists()
        sort(program, root)
        assert order(root) == wanted, order(root)
        assert are_whole(root, files)
    assert halfway, "no kill fell into a sort"


def check_refused(program, root, files, wanted, rng):
    # The same name in a work folder and outside: refused, neither lost; the others come back.
    (root / "TIDYSTK1").mkdir()
    (root / "TIDYSTK1" / files[0]).write_text("other")
    (root / files[1]).rename(root / "TIDYSTK1" / files[1])
    assert "name is taken" in sort(program, root, expected=FAILED)
    assert are_whole(root, files[1:2])
    assert are_whole(root, files[:1])
    assert (root / "TIDYSTK1" / files[0]).read_text() == "other"
    shutil.rmtree(root / "TIDYSTK1")
    # A user's folder named like a plug stays, with what it holds.
    (root / "TIDYST08").mkdir()
    (root / "TIDYST07").mkdir()
    (root / "TIDYST07" / "kept").write_text("kept")
    sort(program, root)
    assert (root / "TIDYST07" / "kept").read_text() == "kept"
    assert (root / "TIDYST08").exists()
    shutil.rmtree(root / "TIDYST07")
    (root / "TIDYST08").rmdir()
    # A second run at once.
    handle = os.open(root, os.O_RDONLY)
    fcntl.flock(handle, fcntl.LOCK_EX)
    assert "Another sort" in sort(program, root / "sub", expected=FAILED)
    os.close(handle)
    # A full drive: nothing moves.
    shuffle(root, files, rng)
    fill(root / "0 filler")
    before = order(root)
    # None left, then enough for one work folder alone.
    for freed in (0, os.statvfs(root).f_frsize):
        os.truncate(root / "0 filler", (root / "0 filler").stat().st_size - freed)
        assert "too little free space" in sort(program, root, expected=FAILED)
        assert order(root) == before
    (root / "0 filler").unlink()
    sort(program, root)
    assert order(root) == wanted
    # Folders that only have the names of a drive that starts a computer.
    for name in ("EFI/BOOT", "boot/grub"):
        (root / name).mkdir(parents=True)
        (root / name / "song.mp3").touch()
    sort(program, root)
    # In a FAT drive's other case.
    (root / "efi/boot/bootx64.efi").touch()
    before = order(root)
    assert "starts a computer" in sort(program, root / "sub", expected=FAILED)
    assert order(root) == before


def check_label_slot(image):
    """That entries lie on both sides of the volume label, which leaves the hole: its place is fatlabel's choice."""
    with image.open("rb") as file:
        file.seek(top_folder_start(file.read(FAT_SECTOR), "fat32"))
        slots = [file.read(SLOT_BYTES) for _ in range(SLOTS_LOOKED_AT)]
    slots = slots[:next(at for at, slot in enumerate(slots) if slot[0] == END_MARK)]
    used = [at for at, slot in enumerate(slots) if slot[0] != DELETED_SLOT_MARK and not is_label(slot)]
    labels = [at for at, slot in enumerate(slots) if slot[0] != DELETED_SLOT_MARK and is_label(slot)]
    assert len(labels) == 1, f"volume labels in the slots {labels}"
    assert min(used) < labels[0] < max(used), f"the volume label is in slot {labels[0]}, the entries in {used}"


def check_label_between(program, image):
    """A volume label written after the files lies between them and does not move: a hole before it stays."""
    short_names = [f"N{number}" for number in range(1, NAMES_BEFORE_LABEL + 1)]
    long_name = "0 " + "x" * max(NAME_LENGTHS)
    # Named like the plugs, one in lower case: they stay the user's.
    users = ["TIDYST00", "tidyst01"]
    wanted = [long_name, *short_names, *users]
    with Mounted(image) as root:
        for name in users:
            (root / name).mkdir()
        (root / users[0] / "kept").mkdir()
        for name in (*short_names, "GAP", long_name):
            make(root / name)
        (root / "GAP").unlink()
    subprocess.run(["fatlabel", image, LABEL], check=True, capture_output=True)
    check_label_slot(image)
    with Mounted(image, "-o", "ro") as root:
        assert "unlock" in sort(program, root, expected=FAILED)
    with Mounted(image) as root:
        sort(program, root)
        assert order(root) == wanted, order(root)
        assert are_whole(root, [long_name, *short_names])
        assert (root / users[0] / "kept").exists()
    check_image("fat32", image)


def check_full_fat16_root(program, image):
    """The top folder of a FAT16 drive cannot grow: nothing moves that would not fit back."""
    assert are_told_apart([f"F{number}" for number in range(1, FAT16_FILES + 1)])
    with Mounted(image) as root:
        for number in range(FAT16_FILES, 0, -1):
            make(root / f"F{number}")
    with image.open("r+b") as file:
        boot = file.read(FAT_SECTOR)
        entries = struct.unpack_from("<H", boot, ROOT_ENTRIES_OFFSET)[0]
        start = top_folder_start(boot, "fat16")
        for slot in range(entries):
            file.seek(start + slot * SLOT_BYTES)
            if file.read(1) == b"F":
                file.seek(start + slot * SLOT_BYTES + FAT16_LOWER_CASE_OFFSET)
                file.write(bytes([FAT16_LOWER_CASE]))
    with Mounted(image) as root:
        before = order(root)
        assert "f1" in before
        assert "too many files" in sort(program, root, expected=FAILED)
        assert order(root) == before
        # Half the entries deleted: what is left fits back and comes out reversed. The names read back in lower
        # case, so the sizes are checked under the names they were made with.
        kept = before[FAT16_FILES // 2 :]
        for name in before[: FAT16_FILES // 2]:
            (root / name).unlink()
        sort(program, root)
        assert order(root) == kept[::-1]
        assert are_whole(root, [name.upper() for name in kept])
    check_image("fat16", image)


def run(program):
    with scratch_folder("fatlabel") as scratch:
        # A folder that is not a stick at all: refused at once, no sorting, no spinning.
        assert "not on a USB stick" in sort(program, scratch, expected=FAILED)
        for kind, command in FORMATS.items():
            image = make_image(Path(scratch) / kind, command)
            with Mounted(image) as root:
                check(program, root)
            check_image(kind, image)
            print(kind, "passed")
        check_label_between(program, make_image(Path(scratch) / "label", FORMATS["fat32"][:-2]))
        check_full_fat16_root(program, make_image(Path(scratch) / "fat16", FAT16))


sys.exit(run_test(run, sys.argv[1]))
