// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "error.h"

#include <expected>
#include <filesystem>

namespace tidystick {

struct SortCounts {
    int folders_seen = 0;
    int folders_reordered = 0;
};

// Puts the entries of a folder on a FAT or exFAT drive, and of every folder in it, in name order (2 before 10).
// Finishes first what an interrupted run left behind.
[[nodiscard]] std::expected<SortCounts, Error> sort_folder(const std::filesystem::path& folder);

} // namespace tidystick
