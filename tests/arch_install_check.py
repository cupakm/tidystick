#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks Arch's install script of the repository (packaging/sources/tidystick.install.in) on scratch copies of
pacman.conf, also edited ones, with a stand-in for pacman-key: ctest arch_install_check."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TEMPLATE = Path(__file__).resolve().parent.parent / "packaging/sources/tidystick.install.in"
MARK = "# Added by the tidystick package, removed with it"
SETUP_MARK = "# Added by the tidystick-repository package, removed with it"
MIRRORLIST = "/etc/pacman.d/tidystick-mirrorlist"
VALUES = {"REPOSITORY_MARK": MARK, "REPOSITORY_SETUP_MARK": SETUP_MARK, "REPOSITORY_MIRRORLIST": MIRRORLIST,
          "REPOSITORY_KEYRING": "/usr/share/tidystick/tidystick.key", "REPOSITORY_FINGERPRINT": "F" * 40}
STOCK = "[options]\nArchitecture = auto\n\n[core]\nInclude = /etc/pacman.d/mirrorlist\n"
HEADER = "[tidystick]"
SIGNED = "SigLevel = Required DatabaseRequired"
INCLUDE = f"Include = {MIRRORLIST}"
BLOCK = f"{MARK}\n{HEADER}\n{SIGNED}\n{INCLUDE}\n"
OTHER = "[multilib]\nInclude = /etc/pacman.d/mirrorlist\n"
EDITED = BLOCK.replace(f"{SIGNED}\n", f"{SIGNED}\nUsage = Sync Search\n")
UNCHANGED_NOTICE = "is as it was"
# Not the mode a new file gets by any usual umask.
OWN_MODE = 0o640

# A small file system: its size, the room left in it when the hook starts, from none to enough for a second copy of the
# longest pacman.conf, and the lines that make a pacman.conf of one page and of three.
SMALL_KIB = 64
FREE_KIB = (0, 4, 8, 12, 16, 32)
PADDING_LINES = (0, 200)
# $1: the folder that is small, $2: KiB left free in it, $3: the hook. The hook's pacman.conf is copied out at the end.
IN_SMALL_FOLDER = f"""
mount -t tmpfs -o size={SMALL_KIB}k none "$1"
cp "$WORK/before" "$WORK/etc/pacman.conf"
free=$(df --output=avail -k "$1" | tail -n 1)
head -c "$((free - $2))K" /dev/zero > "$1/fill"
. "$WORK/tidystick.install"
"$3"
cp "$WORK/etc/pacman.conf" "$WORK/after"
rm "$1/fill"
ls -A "$WORK/etc" "$WORK/tmp" > "$WORK/left"
"""


def commented(text):
    return "".join(f"#{line}\n" for line in text.splitlines())


def active(text):
    """The sections of a pacman.conf, as pacman reads it: header -> its directives."""
    sections, header = {}, ""
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("["):
            header = line
            sections[header] = []
        elif line and not line.startswith("#"):
            sections.setdefault(header, []).append(line)
    return sections


GAWK = shutil.which("gawk")


class ArchInstallTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.addCleanup(self.work.cleanup)
        self.root = root = Path(self.work.name)
        (root / "etc").mkdir()
        (root / "tmp").mkdir()
        self.conf = root / "etc/pacman.conf"
        text = TEMPLATE.read_text()
        for name, value in VALUES.items():
            text = text.replace(f"@TIDYSTICK_{name}@", value)
        self.script = root / "tidystick.install"
        self.script.write_text(text.replace("/etc/pacman.conf", str(self.conf)))
        self.stand_in("pacman-key", "exit 0")
        # The script runs on Arch, whose awk is gawk: Debian's and Ubuntu's mawk ends with status 0 on a full disk too.
        if GAWK:
            self.stand_in("awk", f'exec "{GAWK}" "$@"')
        self.environment = {**os.environ, "PATH": f"{root}:{os.environ['PATH']}", "WORK": str(root),
                            "TMPDIR": str(root / "tmp")}

    def stand_in(self, name, command):
        """A program of that name that the script finds before the system's."""
        program = self.root / name
        program.write_text(f"#!/bin/sh\n{command}\n")
        program.chmod(0o755)

    def run_hook(self, hook, before):
        self.conf.write_text(before)
        subprocess.run(["bash", "-euc", f'. "{self.script}"; {hook}'], check=True, env=self.environment,
                       capture_output=True)
        return self.conf.read_text()

    def test_install_adds_the_section_and_removal_takes_it_back(self):
        installed = self.run_hook("post_install", STOCK)
        self.assertEqual(installed, STOCK + BLOCK)
        self.assertEqual(self.run_hook("pre_remove", installed), STOCK)

    def assert_disabled(self, before, kept):
        after = self.run_hook("pre_remove", before)
        self.assertNotIn(HEADER, active(after))
        self.assertNotIn(INCLUDE, [line for lines in active(after).values() for line in lines])
        self.assertEqual(active(after), kept)

    def test_removal_comments_out_an_edited_section(self):
        self.assert_disabled(STOCK + EDITED, active(STOCK))

    def test_removal_stops_at_the_next_section(self):
        edited = BLOCK.replace(SIGNED, "SigLevel = Optional")
        self.assert_disabled(STOCK + edited + OTHER, active(STOCK + OTHER))
        self.assert_disabled(STOCK + edited + "\n" + OTHER, active(STOCK + OTHER))

    def test_removal_takes_lines_after_an_empty_one_but_no_other_include(self):
        edited = f"{MARK}\n{HEADER}\n\n{SIGNED}\n{INCLUDE}\n\nInclude = /etc/pacman.d/mine.conf\n{OTHER}"
        after = self.run_hook("pre_remove", STOCK + edited)
        sections = active(after)
        self.assertNotIn(HEADER, sections)
        self.assertEqual(sections["[core]"], [*active(STOCK)["[core]"], "Include = /etc/pacman.d/mine.conf"])

    def test_removal_finds_the_section_without_its_mark(self):
        self.assert_disabled(STOCK + BLOCK.replace(f"{MARK}\n", ""), active(STOCK))

    def test_removal_comments_out_the_server_list_where_the_header_is_gone(self):
        after = self.run_hook("pre_remove", STOCK + BLOCK.replace(f"{HEADER}\n", ""))
        self.assertNotIn(INCLUDE, active(after)["[core]"])

    def test_removal_comments_out_the_setup_packages_section_with_a_server_of_its_own(self):
        kept = f"{SETUP_MARK}\n{HEADER}\n{SIGNED}\nServer = https://example.invalid/arch\n"
        self.assert_disabled(STOCK + kept, active(STOCK))

    def test_a_reinstall_adds_the_section_the_removal_commented_out(self):
        kept = STOCK + f"{SETUP_MARK}\n{HEADER}\n{SIGNED}\nUsage = Sync Search\n{INCLUDE}\n"
        removed = self.run_hook("pre_remove", kept)
        self.assertEqual(active(self.run_hook("post_install", removed))[HEADER], [SIGNED, INCLUDE])

    def test_removal_leaves_a_section_of_the_users_own(self):
        own = STOCK + f"{HEADER}\nServer = file:///srv/mine\n"
        self.assertEqual(self.run_hook("pre_remove", own), own)

    def test_a_commented_out_sections_mark_does_not_reach_the_users_own_one(self):
        for mark in (MARK, SETUP_MARK):
            own = STOCK + f"{mark}\n" + commented(BLOCK.replace(f"{MARK}\n", "")) + f"\n{HEADER}\nServer = file:///srv/mine\n"
            self.assertEqual(self.run_hook("pre_remove", own), own)

    def test_an_upgrade_leaves_a_commented_out_section_off(self):
        for off in (f"{MARK}\n" + commented(BLOCK.replace(f"{MARK}\n", "")), commented(BLOCK)):
            self.assertEqual(self.run_hook("post_upgrade", STOCK + off), STOCK + off)

    def test_an_upgrade_without_any_mark_adds_the_section(self):
        self.assertEqual(self.run_hook("post_upgrade", STOCK), STOCK + BLOCK)

    def test_the_setup_packages_edited_section_stays_off(self):
        off = STOCK + f"{SETUP_MARK}\n" + commented(BLOCK.replace(f"{MARK}\n", ""))
        for hook in ("post_install", "post_upgrade"):
            self.assertEqual(self.run_hook(hook, off), off)

    def test_an_untrusted_key_adds_no_section(self):
        self.stand_in("pacman-key", "exit 1")
        for hook in ("post_install", "post_upgrade"):
            self.assertEqual(self.run_hook(hook, STOCK), STOCK)

    @unittest.skipUnless(GAWK, "needs gawk, the awk of Arch")
    def test_a_full_disk_leaves_the_file_whole(self):
        probe = subprocess.run(["unshare", "-rm", "mount", "-t", "tmpfs", "none", str(self.root / "tmp")], check=False,
                               capture_output=True)
        if probe.returncode != 0:
            self.skipTest("no user and mount namespace here")
        for padding in PADDING_LINES:
            stock = "".join(f"# line {number} of a longer pacman.conf, a comment\n" for number in range(padding)) + STOCK
            for hook, before in (("pre_remove", stock + EDITED), ("pre_remove", stock + BLOCK), ("post_install", stock)):
                wanted = self.run_hook(hook, before)
                self.assertNotEqual(wanted, before)
                for folder in ("etc", "tmp"):
                    for free in FREE_KIB:
                        with self.subTest(padding=padding, hook=hook, before=before[-60:], folder=folder, free=free):
                            self.check_small_folder(hook, before, wanted, folder, free)

    def check_small_folder(self, hook, before, wanted, folder, free):
        (self.root / "before").write_text(before)
        ran = subprocess.run(["unshare", "-rm", "bash", "-euc", IN_SMALL_FOLDER, "bash", str(self.root / folder), str(free),
                              hook], check=True, env=self.environment, capture_output=True, text=True)
        after = (self.root / "after").read_text()
        has_room = folder == "tmp" or free == max(FREE_KIB)
        # Between none and enough, either is right: the whole new file, or the old one and the notice.
        if has_room or free > 0 and after != before:
            self.assertEqual(after, wanted)
            self.assertNotIn(UNCHANGED_NOTICE, ran.stderr)
        else:
            self.assertEqual(after, before)
            self.assertIn(UNCHANGED_NOTICE, ran.stderr)
        self.assertEqual((self.root / "left").read_text().split(), [f"{self.root}/etc:", "pacman.conf", f"{self.root}/tmp:"])

    def test_an_interruption_leaves_the_file_whole(self):
        for name in ("TERM", "KILL"):
            # The last step before the new file takes its place.
            self.stand_in("sync", f"kill -{name} $PPID")
            for hook, before in (("pre_remove", STOCK + EDITED), ("post_install", STOCK)):
                with self.subTest(signal=name, hook=hook):
                    self.assertEqual(self.run_hook(hook, before), before)
                    # Only a kill leaves the new file behind, and the next run replaces it.
                    left = ["pacman.conf", "pacman.conf.tidystick-new"] if name == "KILL" else ["pacman.conf"]
                    self.assertEqual(sorted(os.listdir(self.conf.parent)), left)
        (self.root / "sync").unlink()
        self.assertEqual(self.run_hook("post_install", STOCK), STOCK + BLOCK)
        self.assertEqual(os.listdir(self.conf.parent), ["pacman.conf"])

    def test_the_files_mode_and_link_are_kept(self):
        own = self.root / "own.conf"
        self.conf.symlink_to(own)
        for hook, before in (("post_install", STOCK), ("pre_remove", STOCK + BLOCK), ("pre_remove", STOCK + EDITED)):
            with self.subTest(hook=hook, before=before):
                own.write_text(before)
                own.chmod(OWN_MODE)
                self.assertNotEqual(self.run_hook(hook, before), before)
                self.assertTrue(self.conf.is_symlink())
                self.assertEqual(own.stat().st_mode & 0o777, OWN_MODE)


if __name__ == "__main__":
    unittest.main()
