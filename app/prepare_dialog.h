// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive.h"
#include "held_files.h"

#include <QDialog>

#include <optional>

class QCheckBox;
class QGridLayout;
class QLineEdit;
class QPushButton;

namespace tidystick {

// What is about to be erased, the one question (the new name), and the last word.
class PrepareDialog : public QDialog {
    Q_OBJECT

public:
    struct Subject {
        Drive drive;
        // What can be read of it, else nothing.
        std::optional<HeldFiles> held;
        // Not when a partition is only marked so.
        bool starts_computer = false;
        // It holds something else than when it was asked about before.
        bool changed_meanwhile = false;
    };

    explicit PrepareDialog(const Subject& subject, QWidget* parent = nullptr);

    [[nodiscard]] Preparation preparation() const;
    // What was asked about before: filled in again.
    void fill_in(const Preparation& preparation);

private:
    void add_row(QGridLayout* rows, const QString& what, const QString& text);
    QWidget* make_advanced();
    void update_button();

    // What has to be typed in; empty when nothing has.
    QString m_name_to_type;
    QLineEdit* m_label = nullptr;
    QLineEdit* m_typed = nullptr;
    QCheckBox* m_large_files = nullptr;
    QPushButton* m_advanced = nullptr;
    QPushButton* m_erase = nullptr;
};

} // namespace tidystick
