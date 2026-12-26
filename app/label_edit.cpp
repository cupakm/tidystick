// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "label_edit.h"

#include <QCoreApplication>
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
    edit->setPlaceholderText(QCoreApplication::translate("LabelEdit", "No name"));
    return edit;
}

} // namespace tidystick

#include "label_edit.moc"
