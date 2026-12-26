// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <vector>

#include <sys/types.h>

namespace tidystick {

// A file or folder on its way from the computer to the drive.
struct IncomingEntry {
    QString name;
    bool folder = false;
    std::filesystem::path path;
    std::uintmax_t size = 0;
    // Seconds since 1970.
    std::int64_t modified = 0;
    // Its folder's place in the list, which comes before it; -1 for what was dropped itself.
    int parent = -1;
};

struct Incoming {
    std::vector<IncomingEntry> entries;
    // Names of what cannot be read or is no file or folder.
    QStringList left_out;
    // Names of links to folders met inside a folder, left out as they may lead round in a circle.
    QStringList linked_folders;
    // Something was left out as it is on the drive already.
    bool some_on_drive = false;
};

// A folder's path may end in a slash, behind which it has no name.
[[nodiscard]] std::filesystem::path without_end_slash(const std::filesystem::path& path);

// Everything in and under the paths, folders in name order. A link to a file counts as the file; a link to a folder
// met inside a folder is left out, as it may lead round in a circle. A folder whose listing fails halfway is left
// out whole, not added in part. What is on `drive`, the one the files are for, is left out too, also behind a link.
[[nodiscard]] Incoming collect(const std::vector<std::filesystem::path>& paths, const std::stop_token& stop,
                               std::optional<dev_t> drive = {});

} // namespace tidystick
