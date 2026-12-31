#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""The release notes of one version, from the version history, for the packages.

usage: release_notes.py VERSION FORMAT [--history-dir DIR] [--date YYYY-MM-DD]

The source is history/<tag>.html (DIR, default the checkout's history/) in English, German and Slovak, which Help >
About shows too: the h3 "VERSION (DATE)" and the paragraphs and list items after it, up to the next heading. FORMAT is
metainfo (the AppStream release's description: each paragraph and item in English and then with xml:lang in the
other two, so software centres show it with the update in the reader's language), deb (the Debian changelog's entries,
`  * ` items wrapped at 78 columns) or rpm (the RPM changelog's, `- ` items, a % doubled for rpmbuild's macros).
Run by cmake/Packaging.cmake at configure. Exit status 1 and a message when a language has no entry for VERSION or
the languages' entries differ in shape (another count of paragraphs and items, or another order), or, with --date
(a package build's release date), when a language's entry is not headed by that date.
"""
import argparse
import html.parser
import sys
import textwrap
from pathlib import Path
from xml.sax.saxutils import escape

# Beside this script, also where Python runs it isolated (-I).
sys.path.insert(0, str(Path(__file__).resolve().parent))
from languages import LANGUAGES

HISTORY_DIR = Path(__file__).resolve().parent.parent / "history"
# The list's order: English first, without xml:lang; then the translations as the metainfo orders them.
BLOCKS = ("p", "li")
OTHER_HEADINGS = ("h1", "h2", "h4", "h5", "h6")
WIDTH = 78   # lintian warns above 80 columns in debian/changelog
DEB_FIRST, DEB_NEXT = "  * ", "    "
RPM_FIRST, RPM_NEXT = "- ", "  "
# The metainfo template's indentation of the description's children.
INDENT = " " * 8


class NotesError(Exception):
    pass


class History(html.parser.HTMLParser):
    """The version history's entries in order: (heading text, [(tag, text)] of its paragraphs and list items); a block
    inside a block counts as its outer block's text, and any heading ends an entry."""

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.entries = []
        self.heading = None   # the text of the h3 being read
        self.current = None   # the blocks of the entry being collected
        self.block = None     # [tag, text parts] of the block being read

    def handle_starttag(self, tag, attrs):
        if tag == "h3":
            self.heading = []
        elif tag in OTHER_HEADINGS:
            self.current = None
        elif self.current is not None and self.block is None and tag in BLOCKS:
            self.block = [tag, []]

    def handle_endtag(self, tag):
        if tag == "h3" and self.heading is not None:
            self.current = []
            self.entries.append((" ".join("".join(self.heading).split()), self.current))
            self.heading = None
        elif self.block is not None and tag == self.block[0]:
            self.current.append((tag, " ".join("".join(self.block[1]).split())))
            self.block = None

    def handle_data(self, data):
        if self.heading is not None:
            self.heading.append(data)
        elif self.block is not None:
            self.block[1].append(data)


def entry(version, language, history_dir, date=None):
    """The blocks of a version's entry in one language's history; with a date, its heading has to carry it."""
    path = history_dir / f"{language}.html"
    parser = History()
    parser.feed(path.read_text(encoding="utf-8"))
    headings = [(heading, blocks) for heading, blocks in parser.entries if heading.split(" ")[0] == version]
    found = [blocks for _, blocks in headings]
    if len(found) != 1:
        raise NotesError(f"{path}: {len(found)} entries for {version} in the version history, where one is expected: "
                         f"write the release's entry there first, in every language")
    if date is not None and headings[0][0] != f"{version} ({date})":
        raise NotesError(f"{path}: the entry is headed '{headings[0][0]}', the package's release date is {date} (UTC, "
                         f"SOURCE_DATE_EPOCH when set): correct the history's date")
    if not found[0]:
        raise NotesError(f"{path}: the entry for {version} has no paragraph or item")
    return found[0]


def entries(version, history_dir, date=None):
    """The entry in every language, checked to have one shape."""
    found = {language: entry(version, language, history_dir, date) for language in LANGUAGES}
    shape = [tag for tag, _ in found[LANGUAGES[0]]]
    for language, blocks in found.items():
        if [tag for tag, _ in blocks] != shape:
            raise NotesError(f"the {language} entry for {version} has other paragraphs and items than the English one")
    return found


def metainfo(found):
    lines = []
    english = found[LANGUAGES[0]]
    for index, (tag, _) in enumerate(english):
        if tag == "li" and (index == 0 or english[index - 1][0] != "li"):
            lines.append(f"{INDENT}<ul>")
        indent = INDENT + ("  " if tag == "li" else "")
        for language in LANGUAGES:
            mark = "" if language == LANGUAGES[0] else f' xml:lang="{language}"'
            lines.append(f"{indent}<{tag}{mark}>{escape(found[language][index][1])}</{tag}>")
        if tag == "li" and (index == len(english) - 1 or english[index + 1][0] != "li"):
            lines.append(f"{INDENT}</ul>")
    return "\n".join(lines)


def changelog(found, first, following, escape_percent=False):
    texts = [text.replace("%", "%%") if escape_percent else text for _, text in found[LANGUAGES[0]]]
    return "\n".join(textwrap.fill(text, WIDTH, initial_indent=first, subsequent_indent=following,
                                   break_long_words=False, break_on_hyphens=False) for text in texts)


FORMATS = {
    "metainfo": metainfo,
    "deb": lambda found: changelog(found, DEB_FIRST, DEB_NEXT),
    "rpm": lambda found: changelog(found, RPM_FIRST, RPM_NEXT, escape_percent=True),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("version")
    parser.add_argument("format", choices=FORMATS)
    parser.add_argument("--history-dir", type=Path, default=HISTORY_DIR)
    parser.add_argument("--date")
    arguments = parser.parse_args()
    try:
        print(FORMATS[arguments.format](entries(arguments.version, arguments.history_dir, arguments.date)))
    except (NotesError, OSError) as problem:
        print(f"release_notes: {problem}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
