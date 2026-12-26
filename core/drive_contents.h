// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "error.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

#include <sys/types.h>

namespace tidystick {

// The place of an entry in a list of entries; the top folder is the first.
inline constexpr int no_entry = -1;
inline constexpr int top_entry = 0;

struct DriveEntry {
    std::string name;
    bool folder = false;
    std::uintmax_t size = 0;
    // Seconds since 1970.
    std::int64_t modified = 0;
    int parent = no_entry;
    // An entry with another drive mounted on it (a folder is listed empty, as nothing in it is this drive's): never
    // deleted, moved or renamed.
    bool other_drive = false;
    // Where it lies now, from its parent, while an interrupted run's work or rescue folder holds it: "TIDYSTK1/song.mp3",
    // "../TIDYSTK4/album/song.mp3". Else empty.
    std::string left_at;
    // In the order the directory holds them.
    std::vector<int> children;

    bool operator==(const DriveEntry&) const = default;
};

// Everything on a drive, as one reading found it. Entries an interrupted run left in a work folder are listed where
// they belong, behind the others, under a free name where theirs is taken. Two readings are equal when no name, place,
// size or time changed between them.
struct DriveContents {
    dev_t device = 0;
    // An interrupted run left something for the next one to finish.
    bool unfinished = false;
    // Folders below the top one that this user may not list; a reading goes on past them only with `skip_unreadable`.
    int unreadable_folders = 0;
    // A folder comes before what is in it; [top_entry] is the top folder, its name empty.
    std::vector<DriveEntry> entries;

    bool operator==(const DriveContents&) const = default;
};

// Changes nothing. Refuses what no run could change: no FAT or exFAT drive, one that starts a computer.
[[nodiscard]] std::expected<DriveContents, Error> read_drive(const std::filesystem::path& root,
                                                              const std::stop_token& stop = {});

// The same for the core's own use; throws. With `skip_unreadable` a folder this user may not list (lost+found of a
// drive that is not FAT) is left empty and counted, for a reading that only tells what is there.
[[nodiscard]] DriveContents read_contents(const std::filesystem::path& root, const std::stop_token& stop = {},
                                          bool skip_unreadable = false);

// Where the entry belongs, from the drive's top folder: the names as they are listed.
[[nodiscard]] std::filesystem::path path_of(const DriveContents& contents, int entry);

// Where the entry can be read now, from the drive's top folder: through the work folders an interrupted run left, until
// a write brings back what is in them.
[[nodiscard]] std::filesystem::path readable_path_of(const DriveContents& contents, int entry);

// Whether a rescue folder (copy_folders.h) holds it.
[[nodiscard]] bool is_rescued(const DriveContents& contents, int entry);

} // namespace tidystick
