// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "info_dialog.h"

#include "drive_texts.h"

#include <QClipboard>
#include <QDialogButtonBox>
#include <QFile>
#include <QGuiApplication>
#include <QPushButton>
#include <QScrollBar>
#include <QTextCursor>
#include <QTextBrowser>
#include <QTimer>
#include <QTextDocument>
#include <QVBoxLayout>

#include <algorithm>
#include <filesystem>
#include <utility>

namespace tidystick {
namespace {

constexpr int width_characters = 90;
constexpr int height_lines = 40;
// How long the Copy button says that it has copied.
constexpr int copied_shown_ms = 2000;
// The space around a table cell, as a part of the line's height.
constexpr int padding_divisor = 6;

} // namespace

InfoDialog::InfoDialog(InfoSubject subject, InfoReaders& readers, QWidget* parent)
    : QDialog(parent), m_subject(std::move(subject)), m_readers(readers), m_text(new QTextBrowser(this)),
      m_copied(new QTimer(this)) {
    setWindowTitle(tr("Details: %1").arg(drive_word(m_subject.drive)));
    auto* layout = new QVBoxLayout(this);
    m_text->setObjectName(QStringLiteral("text"));
    m_text->setOpenLinks(false);
    layout->addWidget(m_text, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    m_copy = buttons->addButton(tr("Co&py"), QDialogButtonBox::ActionRole);
    m_copy->setObjectName(QStringLiteral("copy"));
    m_copy->setToolTip(tr("Copies this text, without the serial number"));
    connect(m_copy, &QPushButton::clicked, this, &InfoDialog::copy);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    m_copied->setSingleShot(true);
    m_copied->setInterval(copied_shown_ms);
    connect(m_copied, &QTimer::timeout, this, [this] { m_copy->setText(tr("Co&py")); });
    resize(fontMetrics().averageCharWidth() * width_characters, fontMetrics().lineSpacing() * height_lines);
    read_contents();
    show_sections();
}

// Nothing the readings still say reaches this window.
InfoDialog::~InfoDialog() {
    m_readers.contents.drop();
    m_readers.cluster.drop();
}

QString InfoDialog::text_to_copy() const {
    return info_text(info_sections(m_subject));
}

void InfoDialog::show_sections() {
    const int scrolled = m_text->verticalScrollBar()->value();
    const QTextCursor selected = m_text->textCursor();
    const int anchor = selected.anchor();
    const int position = selected.position();
    const QString selected_text = selected.selectedText();
    m_text->setHtml(info_html(info_sections(m_subject), fontMetrics().lineSpacing() / padding_divisor));
    // What is selected stays selected when the same text is still there, else nothing is: a selection must never move
    // to other text.
    const int last = m_text->document()->characterCount() - 1;
    QTextCursor restored = m_text->textCursor();
    restored.setPosition(std::min(anchor, last));
    restored.setPosition(std::min(position, last), QTextCursor::KeepAnchor);
    if (restored.selectedText() == selected_text) {
        m_text->setTextCursor(restored);
    }
    m_text->verticalScrollBar()->setValue(scrolled);
}

void InfoDialog::update_drive(const Drive& drive, const std::optional<DriveDetails>& details) {
    if (drive == m_subject.drive && details == m_subject.details) {
        return;
    }
    const QString before = m_subject.drive.mount_point;
    m_subject.drive = drive;
    m_subject.details = details;
    setWindowTitle(tr("Details: %1").arg(drive_word(drive)));
    if (drive.mount_point != before) {
        if (drive.mount_point.isEmpty()) {
            // Nothing is left to read, and what was read is of a drive that is not there.
            reject();
            return;
        }
        m_subject.facts = {};
        m_subject.cluster_bytes.reset();
        m_subject.cluster_failed = false;
        m_readers.cluster.drop();
        m_cluster_asked = false;
        read_contents();
    }
    read_cluster();
    show_sections();
}

void InfoDialog::copy() {
    QGuiApplication::clipboard()->setText(text_to_copy());
    m_copy->setText(tr("Copied"));
    m_copied->start();
}

// Only a drive that is open is read, and by what is on it, never by opening it.
void InfoDialog::read_contents() {
    const QString place = m_subject.drive.mount_point;
    if (place.isEmpty()) {
        m_subject.state = ContentsState::not_open;
        return;
    }
    m_subject.state = ContentsState::reading;
    m_readers.contents.start([this, place](const std::stop_token& stop, const Background::Post& post) {
        auto facts = read_facts(std::filesystem::path(QFile::encodeName(place).toStdString()), stop);
        post([this, facts = std::move(facts)] {
            if (facts) {
                m_subject.facts = *facts;
            }
            m_subject.state = facts ? ContentsState::read : ContentsState::unreadable;
            show_sections();
        });
    });
    read_cluster();
}

// Asked apart from the contents, and only when the free space is known: the system counts the free clusters before
// that, which takes seconds on a large drive.
void InfoDialog::read_cluster() {
    const QString place = m_subject.drive.mount_point;
    if (place.isEmpty() || !m_subject.drive.free_space || m_subject.cluster_bytes || m_subject.cluster_failed ||
        m_cluster_asked) {
        return;
    }
    m_cluster_asked = true;
    m_readers.cluster.start([this, place](const std::stop_token& /*stop*/, const Background::Post& post) {
        const auto bytes = read_cluster_bytes(std::filesystem::path(QFile::encodeName(place).toStdString()));
        post([this, bytes] {
            m_cluster_asked = false;
            m_subject.cluster_bytes = bytes;
            m_subject.cluster_failed = !bytes.has_value();
            show_sections();
        });
    });
}

} // namespace tidystick
