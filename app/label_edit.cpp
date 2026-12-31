// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "label_edit.h"

#include <QCoreApplication>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QValidator>

namespace tidystick {
namespace {

constexpr int label_width_characters = 16;

class LabelValidator : public QValidator {
    Q_OBJECT

public:
    LabelValidator(FileSystemKind file_system, QObject* parent) : QValidator(parent), m_file_system(file_system) {}

    State validate(QString& input, int& position) const override {
        const QString before = fitting(input.left(position));
        input = fitting(input);
        position = static_cast<int>(before.size());
        return input.size() <= longest_label ? Acceptable : Invalid;
    }

private:
    // Character by character, as the spaces between words stay and only those at the ends go once the name is taken.
    // A half of a surrogate pair that the field's length limit cut off goes with the rest.
    [[nodiscard]] QString fitting(const QString& text) const {
        const QString composed = text.normalized(m_file_system == FileSystemKind::fat ? QString::NormalizationForm_KC
                                                                                        : QString::NormalizationForm_C);
        QString fit;
        for (qsizetype index = 0; index < composed.size(); ++index) {
            QString character(composed[index]);
            if (composed[index].isHighSurrogate() && index + 1 < composed.size() && composed[index + 1].isLowSurrogate()) {
                character += composed[++index];
            } else if (composed[index].isSurrogate()) {
                continue;
            }
            fit += character == u" " ? character : fitted_label(character, m_file_system);
        }
        return fit;
    }

    FileSystemKind m_file_system;
};

QString translated(const char* text) {
    return QCoreApplication::translate("LabelEdit", text);
}

} // namespace

QLabel* plain_label(const QString& text, QWidget* parent) {
    auto* label = new QLabel(text, parent);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    return label;
}

QLineEdit* make_label_edit(FileSystemKind file_system, QWidget* parent) {
    auto* edit = new QLineEdit(parent);
    edit->setMaxLength(static_cast<int>(longest_label));
    edit->setValidator(new LabelValidator(file_system, edit));
    edit->setFixedWidth(edit->fontMetrics().averageCharWidth() * label_width_characters);
    edit->setPlaceholderText(translated(QT_TRANSLATE_NOOP("LabelEdit", "No name")));
    return edit;
}

void add_row(QGridLayout* rows, const QString& what, const QString& text, QWidget* parent) {
    const int row = rows->rowCount();
    rows->addWidget(new QLabel(what, parent), row, 0, Qt::AlignTop);
    rows->addWidget(plain_label(text, parent), row, 1);
}

void add_name_now_row(QGridLayout* rows, const QString& name, QWidget* parent) {
    add_row(rows, translated(QT_TRANSLATE_NOOP("LabelEdit", "Name now:")),
            name.isEmpty() ? translated(QT_TRANSLATE_NOOP("LabelEdit", "None")) : name, parent);
}

void add_new_name_row(QGridLayout* rows, QLineEdit* edit, FileSystemKind file_system, QWidget* parent) {
    auto* label_text = new QLabel(translated(QT_TRANSLATE_NOOP("LabelEdit", "&New name:")), parent);
    label_text->setBuddy(edit);
    const int row = rows->rowCount();
    rows->addWidget(label_text, row, 0);
    auto* label_row = new QHBoxLayout;
    label_row->addWidget(edit);
    // Beside the field, on one line.
    const QString limit_text = file_system == FileSystemKind::fat
                                   ? translated(QT_TRANSLATE_NOOP("LabelEdit", "at most %1 letters and digits"))
                                   : translated(QT_TRANSLATE_NOOP("LabelEdit", "at most %1 characters"));
    auto* limit = plain_label(limit_text.arg(longest_label), parent);
    limit->setWordWrap(false);
    label_row->addWidget(limit);
    label_row->addStretch(1);
    rows->addLayout(label_row, row, 1);
}

} // namespace tidystick

#include "label_edit.moc"
