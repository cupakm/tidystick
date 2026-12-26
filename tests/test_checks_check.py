# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Lists every QtTest function of the test programs that holds no check that can fail, and fails when there is one, when
a test program (`*_test.cpp`) has no function the scan reads, and when there is no test program at all.

A test function (a slot of a `private slots:` section, its `_data` row maker and the set-up slots left out) counts as
checked when its body, or a function of the same file or a test header it calls (by name, through any number of
calls; a call on an object reaches the file's own functions only, matched by name, not by the object's type, and
a qualified one, `item.Base::name(`, is read as plain), holds a check:
a QVERIFY or QCOMPARE of any kind, QFAIL, QTest::ignoreMessage or failOnWarning (each fails on a missing or an extra
message), or qFatal. QFAIL, failOnWarning and qFatal count whatever their arguments, as they fail by themselves; any
other check whose arguments hold no name but true, false and nullptr (QVERIFY(true), QCOMPARE(1, 1)) checks nothing
and does not count. The Python tests are scripts of asserts, not functions: left out.
Sources only, no build needed; tests/test_checks_test.py plants the faults."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST_FOLDER = ROOT / "tests"
TEST_SUFFIXES = {".cpp", ".h"}
# A file by this ending is a test program, so it has test functions.
TEST_PROGRAM_ENDING = "_test.cpp"
# The macros and calls that fail a test.
CHECK = re.compile(
    r"\b(QVERIFY\w*|QCOMPARE\w*|QTRY_\w+|QFAIL|QTest::ignoreMessage|QTest::failOnWarning|qFatal)\s*\("
)
# What marks a header of a program run by hand, whose slots answer the window's questions rather than test: no test header, so a
# test's call of the same name (their action(), which holds a qFatal) is not counted as checked by theirs.
HAND_RUN = "// test_checks: a hand run"
# QtTest's own slots around the tests, which test nothing themselves.
SET_UP_SLOTS = {"initTestCase", "initTestCase_data", "cleanupTestCase", "init", "cleanup"}
# A name in a check's arguments that is a literal and so reads nothing the code under test made.
LITERAL_NAMES = {"true", "false", "nullptr"}
# A name: a number's suffix or hex digits (1u, 0x10) are none.
NAME = re.compile(r"\b[A-Za-z_]\w*")
# Checks that fail by themselves, whatever their arguments: their message is a literal.
FAILS_ALONE = {"QFAIL", "QTest::failOnWarning", "qFatal"}
# Removed before scanning, so braces and names in them count for nothing: comments, and string and character
# literals (a raw string first), in one pass, as a // may stand in a string and a quote in a comment.
COMMENT_OR_LITERAL = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<tag>[^(]*)\(.*?\)(?P=tag)"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.DOTALL)
# A number, whose digit separators (30'000) would read as a character literal's quote; not u8'a', whose 8 is a name's,
# nor the closing quote of '0', which no digit follows.
NUMBER = re.compile(r"\b\d[\w']*")
SEPARATOR = re.compile(r"'(?=[\dA-Fa-f])")
# What stands before a block's brace: a scope (class, struct, namespace) or a function's head, `name(...) ... {`.
CLASS_HEAD = re.compile(r"\b(?:class|struct)\b[^()]*$")
SCOPE_HEAD = re.compile(r"\bnamespace\b[^()]*$|extern\s*\"\"\s*$")
FUNCTION_HEAD = re.compile(r"(?:\w+::)*(?P<name>~?\w+)\s*\([^{};]*\)[\w\s:&<>,\->]*$")
# A call by name; one on an object (`list.contains(`, `fake->check(`) is marked, as it reaches only a function of
# the test's own file (a fixture's helper), never a test header's namesake.
# Where a function of the call graph is defined: the test's own file or a test header.
OWN, HEADER = "own", "header"
CALL = re.compile(r"(?P<member>\.|->)?\s*\b(?P<name>\w+)\s*\(")
# In a class: an access label (`private slots:`, `public:`) or a slot's declaration, `void name()`.
CLASS_TEXT = re.compile(r"\b(?P<access>public|protected|private)\s*(?P<slots>slots|Q_SLOTS)?\s*:(?!:)"
                        r"|\bvoid\s+(?P<slot>\w+)\s*\(\s*(?:void\s*)?\)")


def stripped(text):
    """The source with comments removed and every literal emptied, its line breaks kept."""
    text = NUMBER.sub(lambda number: SEPARATOR.sub("", number.group()), text)

    def emptied(found):
        kept = "" if found.group().startswith("/") else '""'
        return kept + "\n" * found.group().count("\n")

    return COMMENT_OR_LITERAL.sub(emptied, text)


def scan(code):
    """Every function defined at file, namespace or class level (name -> the bodies of that name), and the slots
    declared in a class's `private slots:` sections, in order."""
    found = {}
    slots = []
    # Per open brace: what it opened (scope, class, function, block), a function's name and where its body starts.
    # A class's entry also says whether its declarations are under `private slots:` now.
    stack = []
    last_end = 0

    def class_level(head):
        if not stack or stack[-1][0] != "class" or not all(kind in ("scope", "class") for kind, *_ in stack):
            return
        for match in CLASS_TEXT.finditer(head):
            if match.group("access"):
                stack[-1][3] = bool(match.group("slots")) and match.group("access") == "private"
            elif stack[-1][3]:
                slots.append(match.group("slot"))

    for position, character in enumerate(code):
        if character in ";}":
            if character == ";":
                class_level(code[last_end:position])
            elif stack:
                kind, name, start, _ = stack.pop()
                if kind == "function":
                    found.setdefault(name, []).append(code[start:position])
            last_end = position + 1
        elif character == "{":
            head = code[last_end:position]
            class_level(head)
            in_scopes = all(kind in ("scope", "class") for kind, *_ in stack)
            if not in_scopes:
                kind, name = "block", None
            elif CLASS_HEAD.search(head):
                kind, name = "class", None
            elif SCOPE_HEAD.search(head):
                kind, name = "scope", None
            elif match := FUNCTION_HEAD.search(head):
                kind, name = "function", match.group("name")
            else:
                kind, name = "block", None
            stack.append([kind, name, position + 1, False])
            last_end = position + 1
    return found, slots


def arguments_at(body, start):
    """The text inside the parentheses that open at body[start]."""
    depth = 0
    for position in range(start, len(body)):
        if body[position] == "(":
            depth += 1
        elif body[position] == ")":
            depth -= 1
            if depth == 0:
                return body[start + 1:position]
    return body[start + 1:]


def holds_a_check(body):
    for match in CHECK.finditer(body):
        if match.group(1) in FAILS_ALONE or set(NAME.findall(arguments_at(body, match.end() - 1))) - LITERAL_NAMES:
            return True
    return False


def checked_names(own, shared):
    """The names of the file's own functions that check, themselves or through the functions they call. `own` and
    `shared` map names to bodies, the file's and the test headers'; a plain call reaches both of a name, a call on
    an object only the file's own."""
    bodies = {**{(OWN, name): texts for name, texts in own.items()},
              **{(HEADER, name): texts for name, texts in shared.items()}}
    checked = {node for node, texts in bodies.items() if any(holds_a_check(text) for text in texts)}
    calls = {}
    for node, texts in bodies.items():
        reached = calls.setdefault(node, set())
        for text in texts:
            for call in CALL.finditer(text):
                reached.add((OWN, call.group("name")))
                if not call.group("member"):
                    reached.add((HEADER, call.group("name")))
    grown = True
    while grown:
        grown = False
        for node, reached in calls.items():
            if node not in checked and reached & checked:
                checked.add(node)
                grown = True
    return {name for origin, name in checked if origin == OWN}


def unchecked_tests(folder=TEST_FOLDER):
    found = []
    shared = {}
    files = sorted(path for path in folder.iterdir() if path.suffix in TEST_SUFFIXES)
    if not any(path.name.endswith(TEST_PROGRAM_ENDING) for path in files):
        found.append(f"{folder.name}: no test program")
    codes = {path: stripped(path.read_text()) for path in files}
    hand_runs = {path for path in files if HAND_RUN in path.read_text()}
    # The test headers' helpers (fake drives, the image runs) are called from the programs that include them.
    for path, code in codes.items():
        if path.suffix == ".h" and path not in hand_runs:
            for name, texts in scan(code)[0].items():
                shared.setdefault(name, []).extend(texts)
    for path, code in codes.items():
        if path.suffix != ".cpp":
            continue
        bodies, slots = scan(code)
        where = f"{folder.name}/{path.name}"
        tests = [slot for slot in slots if slot not in SET_UP_SLOTS and not slot.endswith("_data")]
        if not tests:
            if path.name.endswith(TEST_PROGRAM_ENDING):
                found.append(f"{where}: no test function found")
            continue
        checked = checked_names(bodies, shared)
        for slot in tests:
            if slot not in bodies:
                found.append(f"{where}: {slot}: no body found")
            elif slot not in checked:
                found.append(f"{where}: {slot}: no check that can fail")
    return found


def main():
    found = unchecked_tests()
    for line in found:
        print(line)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
