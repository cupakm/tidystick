// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive.h"

#include <QDialog>

class QLineEdit;
class QPushButton;

namespace tidystick {

// The small question for a drive's new name; nothing on the drive is erased.
class RenameDriveDialog : public QDialog {
    Q_OBJECT

public:
    // `file_system` is the one the drive holds, which sets what a name may be.
    RenameDriveDialog(const Drive& drive, FileSystemKind file_system, QWidget* parent = nullptr);

    // The new name as the drive takes it; empty for no name.
    [[nodiscard]] QString label() const;

private:
    void update_button();

    QString m_label_now;
    FileSystemKind m_file_system;
    QLineEdit* m_label = nullptr;
    QPushButton* m_rename = nullptr;
    QPushButton* m_cancel = nullptr;
    bool m_edited = false;
};

} // namespace tidystick
