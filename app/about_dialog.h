// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QDialog>

class QTextBrowser;

namespace tidystick {

// Copyright, no warranty and the licence, as the GPL's section 5(d) asks for, and the version history.
class AboutDialog : public QDialog {
    Q_OBJECT

public:
    explicit AboutDialog(QWidget* parent = nullptr);

private:
    // Opens the text's window over this one, made at the first call, and returns its text to be filled.
    QTextBrowser* open_text_window(QDialog*& window, const QString& title);

    QDialog* m_licence_window = nullptr;
    QDialog* m_history_window = nullptr;
};

} // namespace tidystick
