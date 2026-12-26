// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "rename_drive_dialog.h"

#include "drive_texts.h"
#include "label_edit.h"

#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace tidystick {

RenameDriveDialog::RenameDriveDialog(const Drive& drive, FileSystemKind file_system, QWidget* parent)
    : QDialog(parent),
      m_label_now(drive.label),
      m_file_system(file_system),
      m_label(make_label_edit(file_system, this)) {
    setWindowTitle(tr("Rename drive"));
    auto* layout = new QVBoxLayout(this);
    // A drive with no name of its own is asked by what it is, not by the list's title for it ("Give Stick or card ...").
    const QString maker = QStringList{drive.maker, drive.model}.join(u' ').simplified();
    const bool has_own_name = !drive.label.isEmpty() || !maker.isEmpty();
    layout->addWidget(plain_label(
        has_own_name ? tr("Give %1 a new name. Its files stay as they are.").arg(drive_word(drive))
                     : drive.kind == DriveKind::disk
                           ? tr("Give the external hard disk a new name. Its files stay as they are.")
                           : tr("Give the stick or card a new name. Its files stay as they are."),
        this));

    auto* rows = new QGridLayout;
    rows->setColumnStretch(1, 1);
    rows->addWidget(new QLabel(tr("Name now:"), this), 0, 0);
    rows->addWidget(plain_label(drive.label.isEmpty() ? tr("None") : drive.label, this), 0, 1);

    m_label->setObjectName(QStringLiteral("label"));
    m_label->setText(drive.label);
    auto* label_text = new QLabel(tr("&New name:"), this);
    label_text->setBuddy(m_label);
    rows->addWidget(label_text, 1, 0);
    auto* label_row = new QHBoxLayout;
    label_row->addWidget(m_label);
    // Beside the field, on one line.
    auto* limit = plain_label(file_system == FileSystemKind::fat ? tr("at most %1 letters and digits").arg(longest_label)
                                                                 : tr("at most %1 characters").arg(longest_label),
                              this);
    limit->setWordWrap(false);
    label_row->addWidget(limit);
    label_row->addStretch(1);
    rows->addLayout(label_row, 1, 1);
    layout->addLayout(rows);
    layout->addWidget(plain_label(tr("It is closed for a moment while it is renamed, and opened again."), this));

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    m_rename = buttons->addButton(tr("Rename"), QDialogButtonBox::AcceptRole);
    m_rename->setObjectName(QStringLiteral("rename"));
    m_cancel = buttons->button(QDialogButtonBox::Cancel);
    // Until the field is edited, Enter cancels, so an unasked Enter renames or clears nothing.
    m_cancel->setDefault(true);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    connect(m_label, &QLineEdit::textChanged, this, [this] {
        m_edited = true;
        update_button();
    });
    setMinimumWidth(fontMetrics().averageCharWidth() * question_width_characters);
    update_button();
    m_label->setFocus();
    m_label->selectAll();
}

QString RenameDriveDialog::label() const {
    return fitted_label(m_label->text(), m_file_system);
}

void RenameDriveDialog::update_button() {
    // A FAT name is held in capitals, so one in small letters is no other name; an exFAT name keeps its letters.
    const Qt::CaseSensitivity case_matters =
        m_file_system == FileSystemKind::fat ? Qt::CaseInsensitive : Qt::CaseSensitive;
    m_rename->setEnabled(m_label->text() != m_label_now && label().compare(m_label_now, case_matters) != 0);
    // Rename takes Enter only once the field was edited.
    m_rename->setDefault(m_edited);
    m_cancel->setDefault(!m_edited);
}

} // namespace tidystick
