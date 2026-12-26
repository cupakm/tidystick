// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QLocale>
#include <QString>

#include <span>

class QCoreApplication;

namespace tidystick {

// The language of the program's texts by the settings of this process: the locale Qt reads (LC_ALL, LC_MESSAGES, LANG,
// and the list in LANGUAGE over them), but English when the messages category is the C locale, where gettext, and so
// the desktop's convention, ignores LANGUAGE.
[[nodiscard]] QLocale messages_locale_from_environment();
[[nodiscard]] QLocale messages_locale(const QByteArray& lc_all, const QByteArray& lc_messages, const QByteArray& lang);

// Puts the application's and Qt's own texts into the language of the locale, English when there is none for it.
void install_translations(QCoreApplication& application, const QLocale& locale);

// The language the installed application translator chose ("sk", "de", ..., "en"), so that other parts follow
// the window's language and not only the system locale's first one (LANGUAGE=fr:de: window German, and so the
// manual German too).
[[nodiscard]] QString installed_ui_language();

// A text of Qt's own, with the context Qt translates it in.
struct QtText {
    const char* context;
    const char* text;
};

// Qt's own texts of the standard buttons that the window shows, in the contexts of the generic platform theme and of
// the GNOME one, which Qt uses on a GNOME desktop with other texts ("&Cancel").
[[nodiscard]] std::span<const QtText> qt_button_texts();

} // namespace tidystick
