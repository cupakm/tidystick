// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "background.h"
#include "drive_info.h"

#include <QDialog>

class QPushButton;
class QTextBrowser;
class QTimer;

namespace tidystick {

// The details of one drive for people who want them: selectable text and a button that copies it. Opening it mounts
// nothing and writes nothing; the contents are read only when the drive is open already. Closing it waits for no
// reading: that of `reader` is dropped, and ends by itself. The reader outlives the window, as a reading can hang on a
// failing drive.
class InfoDialog : public QDialog {
    Q_OBJECT

public:
    InfoDialog(InfoSubject subject, Background& reader, QWidget* parent = nullptr);
    ~InfoDialog() override;
    Q_DISABLE_COPY_MOVE(InfoDialog)

    // The drive as the window knows it now: its free space may have come, or it was opened. One that is closed ends the
    // window, as there is nothing left to read.
    void update_drive(const Drive& drive, const std::optional<DriveDetails>& details);
    // What the Copy button puts on the clipboard, as it stands now.
    [[nodiscard]] QString text_to_copy() const;
    // Whether the contents have been read, or found unreadable, or are not to be read.
    [[nodiscard]] ContentsState state() const { return m_subject.state; }

private:
    void show_sections();
    void copy();
    void read_contents();

    InfoSubject m_subject;
    Background& m_reader;
    QTextBrowser* m_text = nullptr;
    QPushButton* m_copy = nullptr;
    QTimer* m_copied = nullptr;
};

} // namespace tidystick
