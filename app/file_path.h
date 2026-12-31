// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QFile>
#include <QString>

#include <filesystem>

namespace tidystick {

// The path of a file that Qt names, in the bytes the system names it with.
[[nodiscard]] inline std::filesystem::path path_of(const QString& name) {
    return QFile::encodeName(name).toStdString();
}

} // namespace tidystick
