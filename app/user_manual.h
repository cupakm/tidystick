// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QUrl>

#include <functional>

class QWidget;

namespace tidystick::manual {

// The user manual is the website's manual page in each language, made from `help/` of the released version;
// the program carries no copy. Help > Manual (F1) opens it in the desktop's browser,
// Help > Website the site's home page.

// The website; the program only hands its addresses to the browser.
inline constexpr const char* website_url = "https://tidystick.marekcupak.com";

// The manual page in a language of the program's texts, by its code: /manual/ for English, /<language>/manual/ for the
// others.
[[nodiscard]] QUrl url_for(const QString& language);

// What opens an address: the desktop's browser; a test sets its own.
using Opener = std::function<bool(const QUrl&)>;
void set_opener(Opener opener);
// Opens the website's home page.
void open_website(QWidget* parent);
// Opens the manual page in the language the window's texts are in, or says its address when no browser opens it.
void open_contents(QWidget* parent);

}  // namespace tidystick::manual
