// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "prepare_dialog.h"

#include "drive_texts.h"
#include "label_edit.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>

namespace tidystick {
namespace {

// Nothing for a label nobody can read.
QString readable(const QString& label) {
    // By whole characters: each half of a pair, as an emoji is, counts as not printable.
    const bool printable = std::ranges::all_of(label.toUcs4(), [](char32_t character) { return QChar::isPrint(character); });
    return printable ? label.simplified() : QString();
}

QStringList part_names(const Drive& drive) {
    QStringList names;
    for (const OtherPart& part : drive.others) {
        const QString label = readable(part.label);
        names.append(label.isEmpty() ? PrepareDialog::tr("a part of %1 without a name").arg(size_text(part.size))
                                     : PrepareDialog::tr("“%1” (%2)").arg(label, size_text(part.size)));
    }
    return names;
}

// The last character Latin-1 holds; one beyond it is one no Latin-1 keyboard types.
constexpr char32_t latin1_last_character = 0xff;

// Typed instead of a name that holds a character no Latin-1 keyboard types; the same in every language.
constexpr QStringView fixed_word_to_type = u"TIDYSTICK";

// Whether the text holds a character beyond Latin-1 that no Latin-1 keyboard types (exFAT keeps any script, also
// symbols like a music note or typographic quotes). Read on the compatibility-folded text, the same fold
// update_button applies: a decomposed mark composing beyond Latin-1 (a + ogonek folds to ą) becomes one character
// beyond Latin-1 there, while one composing into Latin-1 (e + acute folds to é) folds away.
bool holds_untypeable_character(const QString& text) {
    const QString folded = text.normalized(QString::NormalizationForm_KC);
    return std::ranges::any_of(folded, [](QChar character) {
        // A surrogate half stands for one character outside the BMP; both halves lie beyond Latin-1.
        return character.unicode() > latin1_last_character;
    });
}

// One the user can read and type; the fixed word when that holds a character no Latin-1 keyboard types (exFAT keeps
// any script).
QString name_to_type(const Drive& drive, bool& fixed_word) {
    Drive named = drive;
    named.label = readable(drive.label);
    const QString word = drive_word(named);
    fixed_word = holds_untypeable_character(word);
    return fixed_word ? QString(fixed_word_to_type) : word;
}

// Written by something else than a player's kind of device, or not to be known at all.
bool is_foreign(const Drive& drive) {
    return drive.reason == DriveReason::other_file_system || drive.reason == DriveReason::no_file_system;
}

} // namespace

PrepareDialog::PrepareDialog(const Subject& subject, QWidget* parent) : QDialog(parent) {
    const Drive& drive = subject.drive;
    const bool has_other_parts = !drive.others.isEmpty();
    bool fixed_word = false;
    if (subject.starts_computer || drive.marked_active || !subject.held || is_foreign(drive) || has_other_parts || drive.kind == DriveKind::disk) {
        m_name_to_type = name_to_type(drive, fixed_word);
    }
    setWindowTitle(tr("Prepare for player"));
    auto* layout = new QVBoxLayout(this);

    auto* icon = new QLabel(this);
    const int icon_size = style()->pixelMetric(QStyle::PM_MessageBoxIconSize, nullptr, this);
    icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning, nullptr, this)
                        .pixmap(QSize(icon_size, icon_size), devicePixelRatio()));
    QLabel* title = plain_label(tr("Everything on it will be erased. Tidystick cannot bring it back."), this);
    QFont bold = title->font();
    bold.setBold(true);
    title->setFont(bold);
    auto* heading = new QHBoxLayout;
    heading->addWidget(icon, 0, Qt::AlignTop);
    heading->addWidget(title, 1);
    layout->addLayout(heading);
    if (subject.changed_meanwhile) {
        layout->addWidget(plain_label(tr("What is on it changed meanwhile. Look it over once more."), this));
    }

    auto* rows = new QGridLayout;
    rows->setColumnStretch(1, 1);
    const QString maker = QStringList{drive.maker, drive.model}.join(u' ').simplified();
    add_row(rows, drive.kind == DriveKind::disk ? tr("Hard disk:") : tr("Stick or card:"),
            maker.isEmpty() ? size_text(drive.size) : tr("%1, %2").arg(maker, size_text(drive.size)));
    add_row(rows, tr("Name now:"), drive.label.isEmpty() ? tr("None") : drive.label);
    if (!subject.held) {
        add_row(rows, tr("On it:"), drive.reason == DriveReason::no_file_system
                                        ? tr("Nothing that can be read here; it may still hold something")
                                        : tr("Files that cannot be listed here"));
    } else if (subject.held->top_names.isEmpty()) {
        add_row(rows, tr("On it:"), tr("Nothing"));
    } else {
        const QString files = tr("%n file(s), %1", nullptr, subject.held->files)
                                  .arg(size_text(static_cast<qint64>(subject.held->bytes)));
        add_row(rows, tr("On it:"), files + u'\n' + names_text(subject.held->top_names));
    }
    if (has_other_parts) {
        add_row(rows, tr("Also:"), tr("It is divided into several parts. All of them are erased, also what cannot be "
                                      "listed here: %1").arg(part_names(drive).join(QStringLiteral(", "))));
    }
    if (subject.starts_computer || drive.marked_active) {
        add_row(rows, tr("Also:"),
                subject.starts_computer
                    ? tr("It starts a computer or installs a system on one, and will not do so any more.")
                    : tr("It is marked as one that starts a computer. If it does, it will not do so any more."));
    }
    const auto fat_partition = prepared_partition(drive.size, FileSystemKind::fat);
    if (fat_partition.size > 0) {
        add_row(rows, tr("Also:"),
                tr("Only its first %1 can be used afterwards.").arg(size_text(fat_partition.size)));
    }
    layout->addLayout(rows);
    layout->addSpacing(style()->pixelMetric(QStyle::PM_LayoutVerticalSpacing));

    m_label = make_label_edit(FileSystemKind::fat, this);
    m_label->setObjectName(QStringLiteral("label"));
    m_label->setText(prepared_label(drive.label));
    auto* label_text = new QLabel(tr("&New name:"), this);
    label_text->setBuddy(m_label);
    const int row = rows->rowCount();
    rows->addWidget(label_text, row, 0);
    auto* label_row = new QHBoxLayout;
    label_row->addWidget(m_label);
    label_row->addWidget(new QLabel(tr("at most %1 letters and digits").arg(longest_label), this));
    label_row->addStretch(1);
    rows->addLayout(label_row, row, 1);

    layout->addWidget(make_advanced());

    if (!m_name_to_type.isEmpty()) {
        m_typed = new QLineEdit(this);
        m_typed->setObjectName(QStringLiteral("typed"));
        QLabel* ask = plain_label(fixed_word ? tr("To be sure this is the right one, type %1:").arg(m_name_to_type)
                                              : tr("To be sure this is the right one, type its name:") + u'\n' + m_name_to_type,
                                  this);
        ask->setBuddy(m_typed);
        layout->addWidget(ask);
        layout->addWidget(m_typed);
        connect(m_typed, &QLineEdit::textChanged, this, &PrepareDialog::update_button);
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    const bool all_known = subject.held && !has_other_parts;
    const bool empty = all_known && subject.held->top_names.isEmpty();
    m_erase = buttons->addButton(empty                                        ? tr("Prepare")
                                 : all_known && subject.held->files > 0 ? tr("Erase %n file(s)", nullptr, subject.held->files)
                                                                        : tr("Erase everything"),
                                 QDialogButtonBox::AcceptRole);
    m_erase->setObjectName(QStringLiteral("erase"));
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    setMinimumWidth(fontMetrics().averageCharWidth() * question_width_characters);
    update_button();
    m_label->setFocus();
    m_label->selectAll();
}

Preparation PrepareDialog::preparation() const {
    return {.file_system = m_large_files->isChecked() ? FileSystemKind::exfat : FileSystemKind::fat,
            .label = prepared_label(m_label->text())};
}

void PrepareDialog::fill_in(const Preparation& preparation) {
    m_label->setText(preparation.label);
    m_large_files->setChecked(preparation.file_system == FileSystemKind::exfat);
    m_advanced->setChecked(m_large_files->isChecked());
}

void PrepareDialog::add_row(QGridLayout* rows, const QString& what, const QString& text) {
    const int row = rows->rowCount();
    rows->addWidget(new QLabel(what, this), row, 0, Qt::AlignTop);
    rows->addWidget(plain_label(text, this), row, 1);
}

QWidget* PrepareDialog::make_advanced() {
    auto* box = new QWidget(this);
    auto* layout = new QVBoxLayout(box);
    layout->setContentsMargins({});
    m_advanced = new QPushButton(tr("&Advanced"), box);
    m_advanced->setCheckable(true);
    auto* choices = new QWidget(box);
    auto* choices_layout = new QVBoxLayout(choices);
    choices_layout->setContentsMargins({});
    m_large_files = new QCheckBox(tr("Make room for &files over 4 GB (exFAT)"), choices);
    m_large_files->setObjectName(QStringLiteral("large_files"));
    choices_layout->addWidget(m_large_files);
    choices_layout->addWidget(plain_label(tr("Some players do not read a stick or card prepared this way."), choices));
    choices->hide();
    connect(m_advanced, &QPushButton::toggled, this, [this, choices](bool shown) {
        choices->setVisible(shown);
        adjustSize();
    });
    layout->addWidget(m_advanced, 0, Qt::AlignLeft);
    layout->addWidget(choices);
    return box;
}

void PrepareDialog::update_button() {
    // However the drive stores its accents.
    const auto plain = [](const QString& text) {
        return text.normalized(QString::NormalizationForm_KC).simplified().toCaseFolded();
    };
    const bool sure = m_typed == nullptr || plain(m_typed->text()) == plain(m_name_to_type);
    m_erase->setEnabled(sure);
}

} // namespace tidystick
