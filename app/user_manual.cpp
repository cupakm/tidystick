// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "user_manual.h"

#include "translations.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QMessageBox>

#include <utility>

using namespace Qt::StringLiterals;

namespace tidystick::manual {
namespace {

const QString english = u"en"_s;
const QString manual_path = u"/manual/"_s;

bool browser_opens(const QUrl& url) {
    return QDesktopServices::openUrl(url);
}

Opener& opener() {
    static Opener open = browser_opens;
    return open;
}

// Opens the address, or tells where it is when no browser opens it.
void open_or_say(QWidget* parent, const QUrl& url, const char* title, const char* failure) {
    if (opener()(url)) {
        return;
    }
    QMessageBox::information(parent, QCoreApplication::translate("tidystick::manual", title),
                             QCoreApplication::translate("tidystick::manual", failure).arg(url.toString()));
}

}  // namespace

QString language_for(const QLocale& locale) {
    if (locale.language() == QLocale::Slovak) {
        return u"sk"_s;
    }
    if (locale.language() == QLocale::German) {
        return u"de"_s;
    }
    return english;
}

QUrl url_for(const QLocale& locale) {
    const QString language = language_for(locale);
    const QString prefix = language == english ? QString() : u'/' + language;
    return {QString::fromLatin1(website_url) + prefix + manual_path};
}

void set_opener(Opener open) {
    opener() = open ? std::move(open) : Opener(browser_opens);
}

void open_website(QWidget* parent) {
    open_or_say(parent, QUrl(QString::fromLatin1(website_url)), QT_TRANSLATE_NOOP("tidystick::manual", "Website"),
                QT_TRANSLATE_NOOP("tidystick::manual", "The website could not be opened. It is %1."));
}

void open_contents(QWidget* parent) {
    // The manual in the language the window's texts are in, not only the system locale's first one.
    open_or_say(parent, url_for(QLocale(installed_ui_language())), QT_TRANSLATE_NOOP("tidystick::manual", "Manual"),
                QT_TRANSLATE_NOOP("tidystick::manual", "The manual could not be opened. It is %1."));
}

}  // namespace tidystick::manual
