// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the questions about one drive (Prepare for player, Rename drive) are made of alike.
#pragma once

#include "preparation.h"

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

} // namespace tidystick
