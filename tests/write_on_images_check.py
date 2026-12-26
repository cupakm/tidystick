# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks how tests/write_on_images.py judges and clears up its runs, without a build or a mount: a skipped function is
told, a failed run stays a failure when a later image cannot be mounted, and every image is detached, also when starting
its program or detaching another one fails."""
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace
from typing import ClassVar

sys.path.insert(0, str(Path(__file__).resolve().parent))
import images
import write_on_images as tested

SKIP_LINE = "SKIP   : WriteDriveTest::survives_a_kill() ffmpeg is not installed\n"


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class StandIn:
    """A run without an image or a program, by its name: "fails", "passes", "skips" (a function), "goes on" (never ends),
    "stays busy" (never ends, its image is not detached) or "no mount"."""

    ended: ClassVar[list] = []

    def __init__(self, _scratch, name, _environment):
        if name == "no mount":
            raise images.SkippedTest("UDisks mounts nothing here")
        self.name = name
        self.run = SimpleNamespace(spec=SimpleNamespace(kind="fat32"))
        self.image = Path(name)
        returncode = 1 if name == "fails" else 0
        running = name in ("goes on", "stays busy")
        self.process = SimpleNamespace(returncode=returncode, poll=lambda: None if running else returncode)

    def end(self):
        StandIn.ended.append(self.name)
        if self.name == "stays busy":
            raise RuntimeError("stayed mounted")
        return SKIP_LINE if self.name == "skips" else ""


def with_stand_ins(lanes, sleep=None):
    real = tested.Running, tested.check_image, tested.time.sleep
    tested.Running, tested.check_image = StandIn, lambda *_: None
    tested.time.sleep = sleep or (lambda _: None)
    StandIn.ended = []
    try:
        return tested.run_lanes(None, lanes, {})
    finally:
        tested.Running, tested.check_image, tested.time.sleep = real


def check_skips_and_failures():
    failed, skipped = with_stand_ins([["passes", "skips"]])
    check(not failed and len(skipped) == 1 and "survives_a_kill" in skipped[0], f"a skipped function: {failed} {skipped}")
    failed, skipped = with_stand_ins([["fails", "no mount", "passes"]])
    check(failed == ["fails: exit status 1"], f"a failure before an image that does not mount: {failed}")
    check(skipped == ["UDisks mounts nothing here"], f"the image that does not mount: {skipped}")
    check(StandIn.ended == ["fails", "passes"], f"the runs behind it: {StandIn.ended}")


def check_every_image_is_detached():
    def time_limit(_):
        raise SystemExit("time limit")

    try:
        with_stand_ins([["stays busy"], ["goes on"]], time_limit)
    except (RuntimeError, SystemExit):
        pass
    check(StandIn.ended == ["stays busy", "goes on"], f"behind one that stays busy: {StandIn.ended}")


def check_a_program_that_does_not_start():
    detached = []

    class Mounted:
        def __init__(self, image):
            self.image = image

        def __enter__(self):
            return self.image.parent

        def __exit__(self, *_):
            detached.append(self.image)

    real = tested.Mounted, tested.make_special_image
    with tempfile.TemporaryDirectory() as folder:
        tested.Mounted = Mounted
        tested.make_special_image = lambda *_: Path(folder) / "image"
        try:
            tested.Running(folder, tested.Run(tested.FAT32_IMAGE, str(Path(folder) / "missing"), ()), {})
        except OSError:
            pass
        else:
            raise AssertionError("a missing program started")
        finally:
            tested.Mounted, tested.make_special_image = real
    check(len(detached) == 1, f"the image of a program that did not start: {detached}")


def main():
    check_skips_and_failures()
    check_every_image_is_detached()
    check_a_program_that_does_not_start()
    print("write_on_images_check: ok")


if __name__ == "__main__":
    main()
