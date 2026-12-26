// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sort_folder.h"

#include "drive_lock.h"
#include "name_order.h"
#include "set_order.h"

#include <QFile>

#include <algorithm>
#include <exception>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

// Sorts the folder itself; gives back the folders in it, without those another drive is mounted on.
std::vector<fs::path> sort_one(const fs::path& folder, const NameOrder& comes_first, SortCounts& counts) {
    bring_back(folder, {});
    const Names current = names_to_order(folder);
    Names wanted = current;
    std::ranges::stable_sort(wanted, [&comes_first](const std::string& left, const std::string& right) {
        return comes_first(QFile::decodeName(left.c_str()), QFile::decodeName(right.c_str()));
    });
    ++counts.folders_seen;
    if (wanted != current) {
        set_order(folder, wanted);
        ++counts.folders_reordered;
    }
    std::vector<fs::path> inner;
    for (const std::string& name : wanted) {
        if (fs::is_directory(fs::symlink_status(folder / name)) && device_of(folder / name) == device_of(folder)) {
            inner.push_back(folder / name);
        }
    }
    return inner;
}

void sort_tree(const fs::path& root, SortCounts& counts) {
    const NameOrder comes_first;
    std::vector<fs::path> waiting{root};
    while (!waiting.empty()) {
        const fs::path folder = std::move(waiting.back());
        waiting.pop_back();
        std::ranges::move(sort_one(folder, comes_first, counts), std::back_inserter(waiting));
    }
}

// Another drive mounted on an entry of the tree would make the renames of the order fail as busy, so the sort
// refuses before anything moves, naming the entry by its path from the drive's top, as the write path does.
void check_other_drives(const fs::path& root, const fs::path& top) {
    std::vector<fs::path> waiting{root};
    while (!waiting.empty()) {
        const fs::path folder = std::move(waiting.back());
        waiting.pop_back();
        const dev_t device = device_of(folder);
        for (const std::string& name : names_in(folder)) {
            const fs::path path = folder / name;
            if (device_of(path) != device) {
                throw Refusal({ErrorKind::drive_inside_stays, path_from_top(top, path)});
            }
            if (fs::is_directory(fs::symlink_status(path))) {
                waiting.push_back(path);
            }
        }
    }
}

} // namespace

std::expected<SortCounts, Error> sort_folder(const fs::path& folder) {
    try {
        const fs::path real = checked_folder(folder);
        const DriveLock drive(drive_root(real));
        SortCounts counts;
        try {
            check_other_drives(real, drive_root(real));
            sort_tree(real, counts);
        } catch (const std::exception&) {
            drive.try_flush();
            throw;
        }
        drive.flush();
        return counts;
    } catch (const std::exception&) {
        return std::unexpected(error_of_current_exception());
    }
}

} // namespace tidystick
