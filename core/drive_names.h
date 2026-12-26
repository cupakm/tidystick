// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <functional>

namespace tidystick {

// Why a name cannot stand on a FAT or exFAT drive.
enum class NameFault {
    none,
    empty,
    character,  // one of " * / : < > ? \ | or a control character
    end,        // a dot or a space at its end
    too_long,   // over 255 UTF-16 units
    reserved,   // a name of Tidystick's own, or one that makes the file start a computer
};

// Where a name is to stand: some names mean something in some folders.
struct Place {
    // The names from the top folder to the one it stands in; empty for the top folder.
    QStringList path;
    // Of a folder or a file.
    bool folder = false;
};

[[nodiscard]] NameFault fault_in(const QString& name, const Place& place);

// Whether a folder of the top folder with this name is a file manager's folder of deleted files (".Trash", ".Trash-1000").
[[nodiscard]] bool is_trash_name(const QString& name);

// The name itself when a drive can hold it, else the nearest one that it can.
[[nodiscard]] QString name_for_drive(const QString& name, const Place& place);

// What names are compared by: without case, one character for one, as a drive does. It may be stricter than the drive,
// which can then hold two names of one key; none is ever made here.
[[nodiscard]] QString name_key(const QString& name);

// The name, or the first of "name (2)", "name (3)"... (the number before a file's ending) that is free.
[[nodiscard]] QString free_name(const QString& name, bool folder, const std::function<bool(const QString&)>& is_taken);

} // namespace tidystick
