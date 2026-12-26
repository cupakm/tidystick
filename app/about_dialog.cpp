// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "about_dialog.h"

#include "app_icon.h"
#include "translations.h"
#include "user_manual.h"

#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QStyle>
#include <QTextBrowser>
#include <QVBoxLayout>

namespace tidystick {
namespace {

// The window of the licence or of the version history, as a share of the window the About dialog belongs to.
constexpr double text_window_share = 0.5;
// Its text is never smaller, in characters and lines of the licence's fixed font, so that the licence's lines do not wrap.
constexpr int licence_width_characters = 84;
constexpr int licence_height_lines = 16;

// A resource's text, empty when it cannot be opened.
QString resource_text(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

} // namespace

AboutDialog::AboutDialog(QWidget* parent) : QDialog(parent) {
    setWindowTitle(tr("About Tidystick"));
    auto* layout = new QVBoxLayout(this);
    auto* name = new QLabel(tr("Tidystick %1").arg(QCoreApplication::applicationVersion()), this);
    QFont font = name->font();
    font.setBold(true);
    name->setFont(font);
    auto* picture = new QLabel(this);
    const int picture_size = style()->pixelMetric(QStyle::PM_LargeIconSize, nullptr, this);
    picture->setPixmap(app_icon().pixmap(QSize(picture_size, picture_size), devicePixelRatio()));
    auto* heading = new QHBoxLayout;
    heading->addWidget(picture);
    heading->addWidget(name, 1);
    auto* text = new QLabel(tr("Puts files on a USB stick or SD card in the order a player plays them.\n\n"
                               "Copyright © 2026 Marek Cupak\n\n"
                               "Tidystick is free software: you may use it, pass it on and change it under the GNU "
                               "General Public License, version 3 or any later version. It comes with no warranty."),
                            this);
    text->setWordWrap(true);
    text->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    auto* privacy = new QLabel(tr("It works offline, collects no data and sends nothing anywhere; only the manual is on the website. More in it, under Privacy."), this);
    privacy->setObjectName(QStringLiteral("privacyLabel"));
    privacy->setWordWrap(true);
    privacy->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    auto* website = new QLabel(tr("Website: <a href=\"%1\">%1</a>").arg(QString::fromLatin1(manual::website_url)), this);
    website->setObjectName(QStringLiteral("websiteLabel"));
    website->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
    website->setOpenExternalLinks(false);
    // Through the manual's own opener, so a test can catch the opening and a failure says so.
    connect(website, &QLabel::linkActivated, this, [this](const QString&) { manual::open_website(this); });
    // TagLib is linked as a shared library; its licence asks for this notice where it is bundled.
    auto* credits = new QLabel(tr("Audio tags are read by TagLib, free software under the GNU Lesser General Public "
                                  "License, version 2.1, or the Mozilla Public License, version 1.1."),
                               this);
    credits->setWordWrap(true);
    credits->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    // A button box orders its buttons as the desktop does, so it holds Close alone and the other two stand before it.
    auto* show_licence = new QPushButton(tr("Show the licence"), this);
    auto* show_history = new QPushButton(tr("Version history"), this);
    show_licence->setObjectName(QStringLiteral("showLicence"));
    show_history->setObjectName(QStringLiteral("showHistory"));
    auto* close = new QDialogButtonBox(QDialogButtonBox::Close, this);
    auto* buttons = new QHBoxLayout;
    buttons->addStretch(1);
    buttons->addWidget(show_licence);
    buttons->addWidget(show_history);
    buttons->addWidget(close);
    // Enter closes, not the first of the buttons standing before the box.
    close->button(QDialogButtonBox::Close)->setDefault(true);
    connect(show_licence, &QPushButton::clicked, this, [this] {
        QTextBrowser* text = open_text_window(m_licence_window, tr("Licence"));
        text->setObjectName(QStringLiteral("licenceText"));
        text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        text->setPlainText(resource_text(QStringLiteral(":/tidystick/LICENSE")));
    });
    connect(show_history, &QPushButton::clicked, this, [this] {
        QTextBrowser* text = open_text_window(m_history_window, tr("Version history"));
        text->setObjectName(QStringLiteral("versionHistory"));
        text->setHtml(resource_text(QStringLiteral(":/tidystick/history/%1.html").arg(installed_ui_language())));
    });
    connect(close, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addLayout(heading);
    layout->addWidget(text);
    layout->addWidget(privacy);
    layout->addWidget(website);
    layout->addWidget(credits);
    layout->addLayout(buttons);
}

QTextBrowser* AboutDialog::open_text_window(QDialog*& window, const QString& title) {
    if (window == nullptr) {
        window = new QDialog(this);
        window->setWindowTitle(title);
        auto* text = new QTextBrowser(window);
        text->setAccessibleName(title);
        text->setOpenLinks(false);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        text->setTabChangesFocus(true);
        const QFontMetrics metrics(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        text->setMinimumSize(metrics.averageCharWidth() * licence_width_characters,
                             metrics.lineSpacing() * licence_height_lines);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, window);
        connect(buttons, &QDialogButtonBox::rejected, window, &QDialog::reject);
        auto* layout = new QVBoxLayout(window);
        layout->addWidget(text);
        layout->addWidget(buttons);
        const QWidget* main_window = parentWidget() != nullptr ? parentWidget()->window() : this;
        window->resize((QSizeF(main_window->size()) * text_window_share).toSize());
    }
    window->open();
    auto* text = window->findChild<QTextBrowser*>();
    text->setFocus();
    return text;
}

} // namespace tidystick
