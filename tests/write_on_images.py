# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs test programs on mounted FAT32 and exFAT images (UDisks, no root), the images at the same time. Exit status 77:
no mount possible here, or a test function skipped itself that no machine that can run these tests skips."""
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import NamedTuple

from images import (
    DELETED_SLOT_MARK,
    FAT16,
    FORMATS,
    LABEL,
    LABEL_BETWEEN_FILES,
    LABEL_SLOT,
    SLOT_BYTES,
    Mounted,
    SkippedTest,
    check_image,
    is_label,
    make_image,
    run_test,
    scratch_folder,
    top_folder_start,
)
from silent_audio import program_environment, silent_sound

# The boot sector and the FATs of these images lie within the first 4 MiB.
IMAGE_HEAD = 4 * 1024 * 1024
# The window test's function that must run in a process of its own: in a full run an earlier test loads the
# multimedia plugin first, so its console check would pass without the plugin loading in it at all.
QUIET_CONSOLE_FUNCTION = "image_audio_bar_is_quiet_on_the_console"
# The window test's functions that work on the image: the others never touch it, and the test window_test runs them. Those
# of the audio bar play a file, whatever format it lies on, so one format is enough for them.
IMAGE_FUNCTIONS = "image_"
AUDIO_BAR_FUNCTIONS = "image_audio_bar_"
AUDIO_BAR_KIND = "fat32"


class ImageSpec(NamedTuple):
    """An image a function runs on: its name in the scratch folder, the kind fsck checks it as, how it is made, and
    whether its volume label sits between the files (the plug pass runs when the first pass leaves a hole)."""

    name: str
    kind: str
    command: tuple
    label_between_files: bool = False


FAT32_IMAGE = ImageSpec("fat32", "fat32", tuple(FORMATS["fat32"]))
FAT16_IMAGE = ImageSpec("fat16", "fat16", (*FAT16, "-n", LABEL))
PLUG_FAT32_IMAGE = ImageSpec("plug-fat32", "fat32", (*FORMATS["fat32"][:-1], LABEL_BETWEEN_FILES), True)
PLUG_FAT16_IMAGE = ImageSpec("plug-fat16", "fat16", (*FAT16, "-n", LABEL_BETWEEN_FILES), True)
EXFAT_IMAGE = ImageSpec("exfat", "exfat", tuple(FORMATS["exfat"]))
# write_drive_test's functions that are about FAT16 alone, and the ones run on FAT16 besides FAT32.
FAT16_FUNCTIONS = ("fat16_files_leave_a_crowded_top_folder",
                   "a_copy_into_a_subfolder_needs_a_slot_in_a_full_fat16_top_folder",
                   "a_sort_leaves_the_unfinished_copy_its_slot_in_a_full_fat16_top_folder",
                   "a_full_top_folder_during_the_copy_is_refused_as_no_room_for_files",
                   "the_window_says_too_many_files_where_the_write_refuses")
EXFAT_FUNCTIONS = ("a_write_on_a_nearly_full_exfat_drive_goes_through_or_changes_nothing",)
# The ones that take as long as all the others of their program: they run on images of their own, beside them.
KILL_FUNCTIONS = ("survives_a_kill", "survives_a_kill_while_files_are_copied_anew")
FAT16_AND_FAT32_FUNCTIONS = ("makes_any_plan_true", *KILL_FUNCTIONS)
# The plug pass's refusals, each on an image whose label sits between the files, so that the first pass of a sort
# leaves a hole and the plug pass runs.
PLUG_FUNCTIONS = {
    "flushes_each_batch_of_the_plug_pass": PLUG_FAT32_IMAGE,
    "the_plug_pass_is_refused_when_the_space_runs_short": PLUG_FAT32_IMAGE,
    "the_fat16_plug_check_counts_one_slot_per_plug": PLUG_FAT16_IMAGE,
}
# The image of write_drive_test's functions that need one of their own; every other function runs on FAT32 and exFAT.
OWN_IMAGE_FUNCTIONS = {**dict.fromkeys(FAT16_FUNCTIONS, FAT16_IMAGE), **dict.fromkeys(EXFAT_FUNCTIONS, EXFAT_IMAGE),
                       **PLUG_FUNCTIONS}
# A line of Qt Test's log for a function that skipped itself: "SKIP   : Class::function(tag) why". A run names only
# functions that are for its image, so none is expected: one tells of something this machine lacks (ffmpeg, a user
# namespace that may mount), and a pass would hide that nothing was checked.
SKIPPED_LINE = re.compile(r"^SKIP   : (\w+::\w+\(.*)$", re.MULTILINE)
# How often the running programs are looked at.
POLL_SECONDS = 0.1


def label_between_the_files(image, kind):
    """Moves the volume label entry from the first slot of the top folder to LABEL_SLOT, the slots before it
    marked deleted: as if the label had been written after the files."""
    with image.open("r+b") as file:
        boot = file.read(IMAGE_HEAD)
        start = top_folder_start(boot, kind)
        label = boot[start : start + SLOT_BYTES]
        assert is_label(label), "no volume label in the first slot"
        file.seek(start + SLOT_BYTES * LABEL_SLOT)
        file.write(label)
        for slot in range(LABEL_SLOT):
            file.seek(start + SLOT_BYTES * slot)
            file.write(bytes([DELETED_SLOT_MARK]) + bytes(SLOT_BYTES - 1))


def make_special_image(scratch, spec, program, use=""):
    """The image spec describes, made in the scratch folder for the program; use tells two of one kind apart."""
    image = make_image(Path(scratch) / f"{spec.name}-{Path(program).name}{use}", spec.command)
    if spec.label_between_files:
        label_between_the_files(image, spec.kind)
    return image


def functions_of(program, folder, environment):
    # The drive's place comes first, also where nothing is run on it.
    listed = subprocess.run([program, folder, "-functions"], check=True, env=environment, stdout=subprocess.PIPE,
                            text=True).stdout
    return listed.replace("()", "").split()


class Run(NamedTuple):
    """Functions of a program on an image of their own."""

    spec: ImageSpec
    program: str
    functions: tuple
    use: str = ""


def lanes_of(write_test, window_test, scratch, environment):
    """What runs on which image. The lanes run at the same time, the runs of one lane one after another."""
    window_functions = [name for name in functions_of(window_test, scratch, environment) if name.startswith(IMAGE_FUNCTIONS)]
    write_functions = tuple(name for name in functions_of(write_test, scratch, environment)
                            if name not in OWN_IMAGE_FUNCTIONS and name not in KILL_FUNCTIONS)

    def window_on(spec):
        return Run(spec, window_test, tuple(name for name in window_functions
                                            if spec.name == AUDIO_BAR_KIND or not name.startswith(AUDIO_BAR_FUNCTIONS)))

    return [
        # The runs that play, on the test's one sound server: never two at once.
        [window_on(FAT32_IMAGE), Run(FAT32_IMAGE, window_test, (QUIET_CONSOLE_FUNCTION,), "-quiet-console")],
        [window_on(EXFAT_IMAGE)],
        [Run(FAT32_IMAGE, write_test, write_functions)],
        [Run(EXFAT_IMAGE, write_test, write_functions + EXFAT_FUNCTIONS)],
        [Run(spec, write_test, KILL_FUNCTIONS, "-kills") for spec in (FAT32_IMAGE, EXFAT_IMAGE)],
        [Run(FAT16_IMAGE, write_test, FAT16_FUNCTIONS + FAT16_AND_FAT32_FUNCTIONS),
         *(Run(spec, write_test, (function,)) for function, spec in PLUG_FUNCTIONS.items())],
    ]


class Running:
    """A run that has been started: its image mounted and its program going, the output into a file."""

    def __init__(self, scratch, run, environment):
        self.run = run
        self.image = make_special_image(scratch, run.spec, run.program, run.use)
        self.log = self.image.with_name(self.image.name + ".log")
        self.process = None
        self.mounted = Mounted(self.image)
        root = self.mounted.__enter__()
        # Until the caller holds this run, its image is this constructor's to detach.
        try:
            with self.log.open("wb") as output:
                self.process = subprocess.Popen([run.program, root, *run.functions], env=environment, stdout=output,
                                                stderr=subprocess.STDOUT)
        except BaseException:
            self.stop()
            self.mounted.__exit__()
            raise

    def stop(self):
        if self.process is None:
            return
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()

    def end(self):
        """Stops the program if it still goes, shows its output and detaches the image."""
        try:
            self.stop()
            said = self.log.read_text(errors="replace")
            sys.stdout.write(said)
            sys.stdout.flush()
            return said
        finally:
            self.mounted.__exit__()


def end_all(runs):
    """Ends every run: one whose image stays mounted does not leave the others going."""
    first_error = None
    for started in runs:
        try:
            if started is not None:
                started.end()
        except (RuntimeError, OSError) as error:
            first_error = first_error or error
    if first_error:
        raise first_error


def run_lanes(scratch, lanes, environment):
    """Runs every lane to its end and gives back what failed and what skipped. The images are mounted and detached on
    this thread alone, so that a time limit still detaches them (images.run_test)."""
    failed = []
    skipped = []
    waiting = [list(lane) for lane in lanes]
    running = [None] * len(lanes)
    try:
        while any(waiting) or any(running):
            for number, lane in enumerate(waiting):
                if running[number] is None and lane:
                    # Kept beside the failures: a later image that does not mount never turns one into a skip.
                    try:
                        running[number] = Running(scratch, lane.pop(0), environment)
                    except SkippedTest as reason:
                        skipped.append(str(reason))
            time.sleep(POLL_SECONDS)
            for number, started in enumerate(running):
                if started is None or started.process.poll() is None:
                    continue
                running[number] = None
                skipped += SKIPPED_LINE.findall(started.end())
                if started.process.returncode:
                    failed.append(f"{started.image.name}: exit status {started.process.returncode}")
                else:
                    check_image(started.run.spec.kind, started.image)
    finally:
        end_all(running)
    return failed, skipped


def run(programs):
    named = {Path(program).name: program for program in programs}
    if set(named) != {"write_drive_test", "window_test"}:
        raise SystemExit("write_on_images.py needs write_drive_test and window_test")
    with scratch_folder() as scratch, silent_sound() as sound:
        # The window test's audio bar plays: on the test's own sound server (tests/silent_audio.py), never on the
        # computer's devices.
        environment = program_environment(sound)
        lanes = lanes_of(named["write_drive_test"], named["window_test"], scratch, environment)
        failed, skipped = run_lanes(scratch, lanes, environment)
    if failed:
        raise SystemExit("failed: " + "; ".join(failed))
    if skipped:
        raise SkippedTest("not checked here: " + "; ".join(dict.fromkeys(skipped)))


if __name__ == "__main__":
    sys.exit(run_test(run, sys.argv[1:]))
