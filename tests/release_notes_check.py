#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks tools/release_notes.py: on stand-in histories, a version's paragraphs and items in every language, the
metainfo's grouping into one list with the translations marked and XML escaped, the changelogs' wrapping and rpm's %
doubled, and the refusals (no entry, an entry of another shape, an empty entry); on the real histories, every version
of the history has the same shape in every language, so any of them can be released. Sources only: ctest
release_notes_check."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent.parent / "tools"
sys.path.insert(0, str(TOOLS))
import release_notes

VERSION = "2.0.0"
OTHER_VERSION = "1.0.0"


def history(blocks, version=VERSION):
    """A stand-in history: an introduction, VERSION's entry and an older one after it."""
    items = "".join(blocks)
    return (f'<p>Intro.</p>'
            f'<h3>{version} (2027-01-02)</h3>{items}<h3>{OTHER_VERSION} (2026-01-01)</h3><ul><li>Old.</li></ul>')


ENGLISH = ["<p>First &amp; <em>only</em> line.</p>", "<ul>", "<li>One item, 100% sure, with a very long text "
           + "that goes on and on " * 5 + "until it ends.</li>", "<li>Two &lt;items&gt;.</li>", "</ul>"]
GERMAN = ["<p>Erste Zeile.</p>", "<ul>", "<li>Eins.</li>", "<li>Zwei.</li>", "</ul>"]
SLOVAK = ["<p>Prvý riadok.</p>", "<ul>", "<li>Jeden.</li>", "<li>Dva.</li>", "</ul>"]


class ReleaseNotesTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.history = Path(self.work.name)
        self.write({"en": ENGLISH, "de": GERMAN, "sk": SLOVAK})

    def tearDown(self):
        self.work.cleanup()

    def write(self, histories):
        for language, blocks in histories.items():
            (self.history / f"{language}.html").write_text(history(blocks), encoding="utf-8")

    def run_tool(self, form, version=VERSION, date=None):
        return subprocess.run([sys.executable, "-I", str(TOOLS / "release_notes.py"), version, form, "--history-dir",
                               str(self.history), *(["--date", date] if date else [])], capture_output=True, text=True,
                              check=False)

    def test_metainfo_marks_the_translations_and_keeps_one_list(self):
        answer = self.run_tool("metainfo")
        self.assertEqual(answer.returncode, 0, answer.stderr)
        lines = answer.stdout.splitlines()
        self.assertEqual(lines[0].strip(), "<p>First &amp; only line.</p>")
        self.assertEqual(lines[1].strip(), '<p xml:lang="de">Erste Zeile.</p>')
        self.assertEqual(lines[2].strip(), '<p xml:lang="sk">Prvý riadok.</p>')
        self.assertEqual([line.strip() for line in lines].count("<ul>"), 1)
        self.assertIn("<li>Two &lt;items&gt;.</li>", answer.stdout)
        self.assertNotIn("Old.", answer.stdout)
        self.assertNotIn("Intro", answer.stdout)

    def test_the_changelogs_wrap_and_rpm_doubles_the_percent(self):
        deb = self.run_tool("deb").stdout.splitlines()
        self.assertTrue(deb[0].startswith(release_notes.DEB_FIRST))
        self.assertTrue(all(len(line) <= release_notes.WIDTH for line in deb))
        self.assertEqual(sum(line.startswith(release_notes.DEB_FIRST) for line in deb), 3)
        self.assertIn("100% sure", "\n".join(deb))
        rpm = self.run_tool("rpm").stdout
        self.assertIn("100%% sure", rpm)
        self.assertEqual(sum(line.startswith(release_notes.RPM_FIRST) for line in rpm.splitlines()), 3)

    def test_a_missing_entry_another_shape_and_an_empty_entry_are_refused(self):
        self.assertIn("0 entries for 9.9.9", self.run_tool("deb", "9.9.9").stderr)
        self.write({"de": GERMAN[:-2] + ["</ul>"]})
        answer = self.run_tool("metainfo")
        self.assertEqual(answer.returncode, 1)
        self.assertIn("the de entry", answer.stderr)
        self.write({"de": GERMAN, "en": []})
        answer = self.run_tool("deb")
        self.assertEqual(answer.returncode, 1)
        self.assertIn("no paragraph or item", answer.stderr)

    def test_a_release_date_other_than_the_history_s_is_refused(self):
        self.assertEqual(self.run_tool("deb", date="2027-01-02").returncode, 0)
        answer = self.run_tool("deb", date="2027-01-03")
        self.assertEqual(answer.returncode, 1)
        self.assertIn("2027-01-03", answer.stderr)
        # One language alone with another date is refused too.
        (self.history / "sk.html").write_text(
            history(SLOVAK).replace("2027-01-02", "2027-01-01"), encoding="utf-8")
        self.assertIn("sk.html", self.run_tool("metainfo", date="2027-01-02").stderr)

    def test_a_second_entry_of_one_version_is_refused_and_a_nested_block_kept(self):
        self.write({"en": ENGLISH + [f"<h3>{VERSION} (2027-01-03)</h3>", "<p>Again.</p>"]})
        self.assertIn("2 entries for", self.run_tool("deb").stderr)
        self.write({"en": [ENGLISH[0], "<ul>", "<li>Outer <p>inner</p> text.</li>", *ENGLISH[3:]]})
        self.assertIn("Outer inner text.", self.run_tool("deb").stdout)

    def test_every_version_of_the_real_history_has_one_shape_in_every_language(self):
        parser = release_notes.History()
        parser.feed((release_notes.HISTORY_DIR / "en.html").read_text(encoding="utf-8"))
        versions = [heading.split(" ")[0] for heading, _ in parser.entries]
        self.assertTrue(versions)
        for version in versions:
            with self.subTest(version):
                release_notes.entries(version, release_notes.HISTORY_DIR)


if __name__ == "__main__":
    unittest.main()
