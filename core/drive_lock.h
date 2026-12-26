// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <memory>

#include <dirent.h>

namespace tidystick {

// What every change of a drive passes first: the folder's real path, refused (Refusal) when it is not on a FAT or
// exFAT drive, or on one that starts a computer.
[[nodiscard]] std::filesystem::path checked_folder(const std::filesystem::path& folder);

// Keeps a second run off the drive while it lives.
class DriveLock {
public:
    explicit DriveLock(const std::filesystem::path& root);

    // Everything written so far reaches the drive; throws when it does not.
    void flush() const;
    // The same on the way out of a failure, whose error is the one to report.
    void try_flush() const noexcept;

private:
    std::filesystem::path m_root;
    std::unique_ptr<DIR, int (*)(DIR*)> m_folder;
};

} // namespace tidystick
