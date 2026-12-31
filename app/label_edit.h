// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the questions about one drive (Prepare for player, Rename drive) are made of alike.
#pragma once

#include "preparation.h"

class QGridLayout;
class QLabel;
class QLineEdit;
class QString;
class QWidget;

namespace tidystick {

// How wide such a question is at least.
inline constexpr int question_width_characters = 60;

// Text shown as it is, a drive's own name in it too, in as many lines as it takes.
[[nodiscard]] QLabel* plain_label(const QString& text, QWidget* parent);

// The field a drive's name is typed in: it takes only what the file system can hold and makes the rest of the text so
// while it is typed, by the rules in drives/preparation.h.
[[nodiscard]] QLineEdit* make_label_edit(FileSystemKind file_system, QWidget* parent);

// A row below the question's others: what it is about, and the text beside it.
void add_row(QGridLayout* rows, const QString& what, const QString& text, QWidget* parent);
// The row of the name the drive has, or that it has none.
void add_name_now_row(QGridLayout* rows, const QString& name, QWidget* parent);
// The row of the new name: the field of make_label_edit() and, beside it, how much the file system lets it hold.
void add_new_name_row(QGridLayout* rows, QLineEdit* edit, FileSystemKind file_system, QWidget* parent);

} // namespace tidystick
