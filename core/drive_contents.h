// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "error.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

#include <sys/types.h>

namespace tidystick {

// The place of an entry in a list of entries; the top folder is the first.
inline constexpr int no_entry = -1;
inline constexpr int top_entry = 0;

// What the time of a file on a drive can tell, in seconds. FAT keeps one in steps of two seconds.
inline constexpr std::int64_t time_step = 2;
// 1980-01-02: a drive keeps times from 1980 on (a day later, for any time zone), so an older one of the computer is another one
// there. For whether two entries are one file.
inline constexpr std::int64_t first_time = 315'619'200;
// 1981-01-01: what has an earlier date was written without a clock or keeps none. For where a date wrongly taken for none costs
// no file: more is read then, or the bytes are compared as well.
inline constexpr std::int64_t earliest_told_time = 347'155'200;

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
    // Of the top folder, where it has a fixed number (fixed_slots_of).
    std::optional<std::uintmax_t> top_slots;
    // The most of its free clusters that the system may not give (clusters_not_found).
    std::uintmax_t clusters_not_found = 0;
    // A folder comes before what is in it; [top_entry] is the top folder, its name empty.
    std::vector<DriveEntry> entries;

    bool operator==(const DriveContents&) const = default;
};

// TIDYSTK.TMP in the top folder, as an interrupted run of 1.2.4 or before left it (leftover_copy.h).
struct UnfinishedCopy {
    std::uintmax_t size = 0;
    // Its bytes with those of the files (compare_with_files), which can take minutes. Until then the rest says nothing, and it
    // counts as one that stays.
    bool compared = false;
    // The files that may be on its clusters, by their places in the contents.
    std::vector<int> sharers;
    // Those of them that could not be read, and so cannot be copied.
    std::vector<int> unreadable;
    // A folder lies on them, or they cannot be read: it has to stay.
    bool stays = false;

    bool operator==(const UnfinishedCopy&) const = default;
};

// What an interrupted run left that a reading does not list, for the room a write takes (plan_room.h): beside the contents,
// as two readings of the same files are equal whatever of it is there.
struct Leftovers {
    // Of the files in copies that are worth nothing: the next write removes them before all else.
    std::vector<std::uintmax_t> file_sizes;
    std::optional<UnfinishedCopy> unfinished_copy;
    // The files that a rescue folder holds, by their place in the contents, each with the size of the old one that is still
    // in its place and goes before it comes back.
    std::map<int, std::uintmax_t> rescued;
    // The folders, by their place in the contents, that a work folder is in.
    std::set<int> with_work_folder;
    // Those that do not hold their entries as they are listed: these, and what a rescued file is to come back to.
    std::set<int> out_of_order;

    bool operator==(const Leftovers&) const = default;
};
// Empty, and the drive is not asked, where the reading found nothing unfinished; throws. TIDYSTK.TMP is not compared yet.
[[nodiscard]] Leftovers leftovers_on(const std::filesystem::path& root, const DriveContents& contents);

struct DriveReading {
    DriveContents contents;
    Leftovers leftovers;
};

// Changes nothing. Refuses what no run could change: no FAT or exFAT drive, one that starts a computer.
[[nodiscard]] std::expected<DriveReading, Error> read_drive(const std::filesystem::path& root,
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

// Where a rescued file belongs before anything is brought back, from the drive's top folder.
[[nodiscard]] std::filesystem::path place_of_rescued(const DriveContents& contents, int entry);

} // namespace tidystick
