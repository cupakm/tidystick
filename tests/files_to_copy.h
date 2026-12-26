// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "arrangement.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <vector>

// The new files the list's write copies to the drive.
[[nodiscard]] inline int files_to_copy(const tidystick::Arrangement& list) {
    const tidystick::DrivePlan plan = list.write_plan();
    int files = 0;
    std::vector<int> reached{tidystick::top_entry};
    for (std::size_t next = 0; next < reached.size(); ++next) {
        const tidystick::PlannedEntry& entry = plan.at(static_cast<std::size_t>(reached[next]));
        files += !entry.folder && entry.on_drive == tidystick::no_entry && entry.replaces == tidystick::no_entry ? 1 : 0;
        std::ranges::copy(entry.children, std::back_inserter(reached));
    }
    return files;
}
