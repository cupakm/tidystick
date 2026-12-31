// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "arrangement.h"
#include "drive.h"

#include <QIcon>
#include <QString>
#include <QStringList>

#include <cstdint>

namespace tidystick {

// A size as it is printed on a stick's packing.
[[nodiscard]] QString size_text(qint64 bytes);
// A file's or a folder's size in the same units: one decimal below 10 of a unit, none above.
[[nodiscard]] QString file_size_text(std::uintmax_t bytes);
// Its maker and model as one name; empty when it has neither.
[[nodiscard]] QString maker_and_model(const Drive& drive);
// What the user knows the drive by: its name, else its maker and model. Whether it is a stick or a card is only a guess,
// so the texts fit both.
[[nodiscard]] QString drive_word(const Drive& drive);
// The same with its size.
[[nodiscard]] QString drive_name(const Drive& drive);
[[nodiscard]] QIcon drive_icon(const Drive& drive);
// Why the drive cannot be changed, and what to do.
[[nodiscard]] QString locked_text(const Drive& drive);
// Why the drive is locked or warned of, in a sentence; empty when nothing stands in the way.
[[nodiscard]] QString reason_text(const Drive& drive);
// That there is more on the drive than what is shown; empty when there is not.
[[nodiscard]] QString parts_text(const Drive& drive);
// What to know before the drive is changed: from a camera or a phone, or one that may start a computer.
[[nodiscard]] QStringList warnings(const Drive& drive, const Arrangement& arrangement);
// Why a name cannot be given, for the person who is typing it; empty for none.
[[nodiscard]] QString name_problem_text(NameProblem problem);
// The first names, and how many more there are.
[[nodiscard]] QString names_text(const QStringList& names);
// For a tooltip that may hold a name or a title: Qt reads one that looks like HTML as that ("<i>live</i>.mp3"), so such
// a text is escaped.
[[nodiscard]] QString plain_tool_tip(const QString& text);
[[nodiscard]] QString mount_error_text(DriveError error);
[[nodiscard]] QString eject_error_text(DriveError error);
[[nodiscard]] QString prepare_error_text(DriveError error);
[[nodiscard]] QString rename_error_text(DriveError error);

} // namespace tidystick
