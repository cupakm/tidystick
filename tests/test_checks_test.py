#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks tests/test_checks_check.py on test programs of its own: a function without a check that can fail, a program
without a function the scan reads and a folder without a program are named, and what checks, itself or through a helper,
passes. Sources only: ctest test_checks_test."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_checks_check as checker

PROGRAM = """class ATest : public QObject {{
    Q_OBJECT

private slots:
    void initTestCase() {{ prepare(); }}
{slots}
private:
    void helper() {{ QCOMPARE(m_list.size(), 1); }}
}};
"""
CHECKED = "    void one() { QVERIFY(m_list.isEmpty()); }\n"


class CheckerTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.addCleanup(self.work.cleanup)
        self.folder = Path(self.work.name) / "tests"
        self.folder.mkdir()

    def found(self, slots, name="a_test.cpp"):
        (self.folder / name).write_text(PROGRAM.format(slots=slots))
        return checker.unchecked_tests(self.folder)

    def test_functions_that_check_pass(self):
        self.assertEqual(self.found(f"{CHECKED}    void two() {{ helper(); }}\n    void three(void) {{ QFAIL(\"no\"); }}\n"), [])

    def test_a_function_without_a_check_fails(self):
        for body in ("run();", "QVERIFY(true);", "// QVERIFY(m_list.isEmpty());", "QCOMPARE(1, 1);"):
            with self.subTest(body=body):
                self.assertEqual(self.found(f"{CHECKED}    void two() {{\n{body}\n}}\n"),
                                 ["tests/a_test.cpp: two: no check that can fail"])

    def test_a_function_declared_with_void_is_read(self):
        self.assertEqual(self.found(f"{CHECKED}    void two(void) {{ run(); }}\n"), ["tests/a_test.cpp: two: no check that can fail"])

    def test_a_function_without_its_body_fails(self):
        self.assertEqual(self.found(f"{CHECKED}    void two();\n"), ["tests/a_test.cpp: two: no body found"])

    def test_a_program_whose_functions_are_not_read_fails(self):
        self.assertEqual(self.found("    auto one() -> void { QVERIFY(m_list.isEmpty()); }\n"),
                         ["tests/a_test.cpp: no test function found"])

    def test_a_folder_without_a_program_fails(self):
        self.assertEqual(checker.unchecked_tests(self.folder), ["tests: no test program"])
        self.assertEqual(self.found(CHECKED, "session.cpp"), ["tests: no test program"])


if __name__ == "__main__":
    unittest.main()
