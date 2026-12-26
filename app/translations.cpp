// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "translations.h"

#include "locale_setting.h"

#include <QCoreApplication>
#include <QLibraryInfo>
#include <QLocale>
#include <QTranslator>

#include <array>

namespace tidystick {
namespace {

// What install_translations loaded, as a bare language code.
QString& ui_language_slot() {
    static QString language = QStringLiteral("en");
    return language;
}

// Qt's own texts of the buttons the window uses. A Qt translation may lack some (qtbase's Slovak has neither "Cancel"
// in the platform theme's context, which is where Qt 6 takes it from, nor the GNOME theme's context at all), so ours
// are in front of Qt's.
constexpr std::array qt_buttons{QtText{"QPlatformTheme", QT_TRANSLATE_NOOP("QPlatformTheme", "Cancel")},
                                QtText{"QPlatformTheme", QT_TRANSLATE_NOOP("QPlatformTheme", "Close")},
                                QtText{"QGnomeTheme", QT_TRANSLATE_NOOP("QGnomeTheme", "&Cancel")},
                                QtText{"QGnomeTheme", QT_TRANSLATE_NOOP("QGnomeTheme", "&Close")}};

} // namespace

std::span<const QtText> qt_button_texts() {
    return qt_buttons;
}

QLocale messages_locale(const QByteArray& lc_all, const QByteArray& lc_messages, const QByteArray& lang) {
    return is_c_locale(locale_setting(lc_all, lc_messages, lang)) ? QLocale(QLocale::English) : QLocale();
}

QLocale messages_locale_from_environment() {
    return messages_locale(qgetenv("LC_ALL"), qgetenv("LC_MESSAGES"), qgetenv("LANG"));
}

void install_translations(QCoreApplication& application, const QLocale& locale) {
    const QString folder = QStringLiteral(":/i18n");
    const QString name = QStringLiteral("tidystick");
    const QString separator = QStringLiteral("_");
    auto* ours = new QTranslator(&application);
    // Qt's own buttons are in the same language as ours: a window in two languages helps nobody.
    if (ours->load(locale, name, separator, folder)) {
        ui_language_slot() = ours->language().section(u'_', 0, 0);
        auto* qt = new QTranslator(&application);
        if (qt->load(QLocale(ours->language()), QStringLiteral("qtbase"), separator,
                     QLibraryInfo::path(QLibraryInfo::TranslationsPath))) {
            QCoreApplication::installTranslator(qt);
        }
        QCoreApplication::installTranslator(ours);
    } else if (ours->load(name + separator + QStringLiteral("en"), folder)) {
        // For the plural forms.
        ui_language_slot() = QStringLiteral("en");
        QCoreApplication::installTranslator(ours);
    }
}

QString installed_ui_language() {
    return ui_language_slot();
}

} // namespace tidystick
