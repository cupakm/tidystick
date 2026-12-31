// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_conversion.h"
#include "drive_contents.h"
#include "error.h"

#include <QString>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace tidystick {

// FAT's file size has 32 bits.
inline constexpr std::uintmax_t largest_fat_file = 0xffffffffU;

// An entry as the user wants it.
struct PlannedEntry {
    std::string name;
    bool folder = false;
    // Its place in the DriveContents the user saw; no_entry when it is new.
    int on_drive = no_entry;
    // The file to copy when it is new; a new folder has none.
    std::filesystem::path source;
    int parent = no_entry;
    // In the wanted order.
    std::vector<int> children;
    // An entry of the drive that the user wants gone, with everything in it that is not moved out: it hangs on no folder,
    // and only what is marked so is ever deleted.
    bool deleted = false;
    // A song made on its way to the drive: its source converted to another format, in a folder of the computer, before
    // anything on the drive changes. The source is a file of the computer, or the file of the drive that `replaces`
    // names: an entry of the plan marked deleted, which goes only once the converted one is whole on the drive.
    std::optional<Conversion> conversion;
    int replaces = no_entry;

    bool operator==(const PlannedEntry&) const = default;
};

// [top_entry] is the top folder. Every entry of the DriveContents hangs on it or is marked deleted.
using DrivePlan = std::vector<PlannedEntry>;

// Only checking and converting leave the drive as it is. While moving, entries get their new places and names, and what an
// interrupted run left comes back.
enum class WritePhase { checking, converting, moving, deleting, copying, ordering, finishing };

struct WriteProgress {
    WritePhase phase = WritePhase::checking;
    // Of the new files; while converting, of the songs to convert.
    std::uintmax_t bytes_done = 0;
    std::uintmax_t bytes_total = 0;
    // The file being converted or copied.
    std::string name;
};

struct WriteCounts {
    int files_copied = 0;
    int folders_reordered = 0;
    int entries_deleted = 0;
    int songs_converted = 0;
    // The songs ffmpeg could not convert, each left out, and the rest was written. A trouble of the computer is none of
    // them: it refuses the write. A new one is known by its source's name; one of the drive by the name it has now: it
    // stands where the converted one was to, under the first of names_left_out() that is free.
    std::vector<std::string> not_converted;
    // The songs that were to be converted to a format they are in already, by that format: each is written as it is, under
    // the name the plan gives it.
    std::map<AudioFormat, int> converted_already;
};

// The names a song of the drive can have after a write that could not convert it, in the order in which the write tries
// them: the name its copy was to have, with the song's own ending in place of the format's, then that with a number behind
// it. Nothing else is taken off, as the user may have typed the name: "Song Vol. 2" becomes "Song Vol. 2.flac".
[[nodiscard]] std::vector<QString> names_left_out(const std::string& copy, AudioFormat target, const std::string& original);

// Makes the drive what the plan says: converts the songs to convert into a folder of the computer (one ffmpeg cannot
// convert is left out, and the rest goes on), finishes what an interrupted run left, deletes what was marked and has no
// replacement coming, moves and renames, copies, deletes what the copies replace, then sets the order by sort_folder's
// rules, reads it back and waits until everything is on the drive. Refuses without a change when the drive is not as
// it was seen, when the plan does not fit on it, or when the converted songs do not fit on this computer. A stop ends it
// between two steps: what is on the drive by then stays, whole, and the rest can be written by another plan. `report` is
// called often, on this thread.
[[nodiscard]] std::expected<WriteCounts, Error> write_drive(const std::filesystem::path& root,
                                                            const DriveContents& seen, const DrivePlan& wanted,
                                                            const std::function<void(const WriteProgress&)>& report,
                                                            const std::stop_token& stop);

} // namespace tidystick
