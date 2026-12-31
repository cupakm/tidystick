# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later

"""The languages of the program's texts, from i18n/languages.txt, the one list of them; for the scripts."""

import re
from pathlib import Path

LIST = Path(__file__).resolve().parent.parent / "i18n" / "languages.txt"
# English first.
LANGUAGES = tuple(re.findall(r"^[a-z]+$", LIST.read_text(encoding="utf-8"), re.MULTILINE))
# Each language's locale, for the scripts that start the program in it or set a system up for it.
LOCALE_OF = {"en": "en_US", "de": "de_DE", "sk": "sk_SK"}
TRANSLATED_LOCALES = tuple(LOCALE_OF[language] for language in LANGUAGES[1:])
