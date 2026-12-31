// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Changes of a drive in an order that leaves it sound when it is pulled between two of them. The system writes a folder's
// entries and the list of the free clusters each when it likes: an entry whose clusters count as free is a file that the
// next one is written over, or on FAT one that turns the drive read-only when it is read.
#pragma once

#include "open_file.h"

#include <cstddef>
#include <filesystem>
#include <set>
#include <vector>

namespace tidystick {

// Writes all of the drive that the folder is on, and waits for it (syncfs). It is not for what holds a file or folder open
// already: Linux tells each open one of a failed write once, so DriveLock::flush, at the end, still tells of an error that
// was dropped here.
void flush_drive(const std::filesystem::path& folder);

// Its cluster is taken on the drive before its name is there. False when there is something of that name.
[[nodiscard]] bool make_folder(const std::filesystem::path& path);

// Removes files and empty folders: their names leave the drive before their clusters are free.
class Removals {
public:
    Removals() = default;
    // What was removed is written also when an error ends the work; one here has nobody to go to.
    ~Removals();
    Removals(const Removals&) = delete;
    Removals& operator=(const Removals&) = delete;
    Removals(Removals&&) = delete;
    Removals& operator=(Removals&&) = delete;

    // Throws the system's error when it stays.
    void remove(const std::filesystem::path& path, bool folder);
    // All of them are off the drive when this returns.
    void write_back();

private:
    // Removed, and held so that the system does not give their clusters back.
    std::vector<OpenFile> m_held;
    std::set<std::filesystem::path> m_folders;
};

} // namespace tidystick
