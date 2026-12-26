// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What tells a drive that starts a computer, or installs a system on one, by the files on it.
#pragma once

#include <QStringList>

#include <filesystem>
#include <optional>

namespace tidystick {

// How many names the path of such a file has at most.
inline constexpr qsizetype deepest_boot_file = 4;

// Whether a file at this place is such a one; the path's names begin at the drive's top folder. A folder never is, and
// neither is a file of such a name in another place.
[[nodiscard]] bool is_boot_file(const QStringList& path);

// Such a file on the drive, its path from the top folder. Throws when a folder it may be in cannot be read, a
// Refusal by its name when that is damaged.
[[nodiscard]] std::optional<std::filesystem::path> find_boot_file(const std::filesystem::path& root);

} // namespace tidystick
