#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prints what the package's own repository source takes from packaging/repository/repository.toml, as NAME=VALUE lines
for cmake/Packaging.cmake: the repository's address, the signing key's fingerprint, and per family the suites it serves.

usage: repository_values.py FILE"""
import sys
import tomllib
from pathlib import Path


def main():
    repository = tomllib.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
    print(f"URL={repository['site']}{repository['site_path']}")
    print(f"FINGERPRINT={repository['key_fingerprint'].replace(' ', '')}")
    suites = {}
    for release in repository["releases"].values():
        suites.setdefault(release["family"], []).append(release["suite"])
    for family, served in suites.items():
        print(f"SUITES_{family.upper()}={','.join(served)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
