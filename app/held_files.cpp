// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "held_files.h"

#include "boot_files.h"
#include "drive_contents.h"

#include <QFile>

#include <exception>

namespace tidystick {

std::optional<HeldFiles> look_at(const std::filesystem::path& root, const std::stop_token& stop) {
    try {
        const DriveContents contents = read_contents(root, stop);
        HeldFiles held{.boot_files = find_boot_file(root).has_value()};
        for (const DriveEntry& entry : contents.entries) {
            held.files += entry.folder ? 0 : 1;
            held.bytes += entry.size;
            if (entry.parent == top_entry) {
                held.top_names.append(QFile::decodeName(entry.name.c_str()));
            }
        }
        return held;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

} // namespace tidystick
