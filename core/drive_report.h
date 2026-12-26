// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What a drive holds, counted for the details window: files by ending, the trash, and whether each folder is in name
// order. Nothing here touches the drive.
#pragma once

#include "drive_contents.h"

#include <QString>

#include <cstdint>
#include <vector>

namespace tidystick {

struct FileType {
    // In lower case, without the dot; empty for a name without an ending.
    QString ending;
    int files = 0;
    std::uintmax_t bytes = 0;

    bool operator==(const FileType&) const = default;
};

// A file manager's folder of deleted files, in the top folder.
struct TrashFolder {
    QString name;
    int files = 0;
    std::uintmax_t bytes = 0;

    bool operator==(const TrashFolder&) const = default;
};

// A folder whose entries are not in name order on the drive.
struct UnorderedFolder {
    // From the top folder, "/" for it.
    QString path;
    int entries = 0;
    // The fewest entries that have to move to bring the folder into order.
    int out_of_place = 0;

    bool operator==(const UnorderedFolder&) const = default;
};

// The trash and what is in it count under the trash alone: not in the totals, not in the order.
struct ContentsReport {
    int files = 0;
    // Without the top folder.
    int folders = 0;
    // Folders this user may not list: they count in `folders`, what is in them is missing from every count here.
    int unreadable_folders = 0;
    std::uintmax_t bytes = 0;
    // The most bytes first.
    std::vector<FileType> types;
    std::vector<TrashFolder> trash;
    // Folders with two entries or more, and how many of them are in name order.
    int ordered_folders = 0;
    int folders_in_order = 0;
    // The most out of place first.
    std::vector<UnorderedFolder> unordered;

    bool operator==(const ContentsReport&) const = default;
};

[[nodiscard]] ContentsReport report_on(const DriveContents& contents);

} // namespace tidystick
