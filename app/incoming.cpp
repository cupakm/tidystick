// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "incoming.h"

#include "name_order.h"

#include <QFile>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <system_error>

#include <sys/stat.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

void add(Incoming& incoming, const fs::path& given, int parent, std::optional<dev_t> drive) {
    const fs::path path = without_end_slash(given);
    const QString name = QFile::decodeName(path.filename().c_str());
    struct stat status{};
    const bool dropped = parent < 0;
    const bool known = stat(path.c_str(), &status) == 0;
    const bool folder = known && S_ISDIR(status.st_mode) && (dropped || !fs::is_symlink(path));
    const bool file = known && S_ISREG(status.st_mode);
    if (known && !dropped && S_ISDIR(status.st_mode) && fs::is_symlink(path)) {
        // A link to a folder met inside a folder: its own notice, not the "could not be read" of the rest.
        incoming.linked_folders.append(name);
        return;
    }
    // Also what a link leads to: a write that deletes or moves that file would find it gone when it copies it.
    if (known && status.st_dev == drive) {
        incoming.some_on_drive = true;
        return;
    }
    if ((!folder && !file) || access(path.c_str(), R_OK) != 0) {
        incoming.left_out.append(name);
        return;
    }
    incoming.entries.push_back({.name = name,
                                .folder = folder,
                                .path = path,
                                .size = folder ? 0 : static_cast<std::uintmax_t>(status.st_size),
                                .modified = status.st_mtim.tv_sec,
                                .parent = parent});
}

// The paths in a folder, in name order.
std::vector<fs::path> paths_in(const fs::path& folder, std::error_code& error) {
    std::vector<fs::path> paths;
    for (fs::directory_iterator entry(folder, error); !error && entry != fs::directory_iterator();
         entry.increment(error)) {
        paths.push_back(entry->path());
    }
    std::ranges::sort(paths, [comes_first = NameOrder()](const fs::path& left, const fs::path& right) {
        return comes_first(QFile::decodeName(left.filename().c_str()), QFile::decodeName(right.filename().c_str()));
    });
    return paths;
}

} // namespace

fs::path without_end_slash(const fs::path& path) {
    return path.has_filename() ? path : path.parent_path();
}

Incoming collect(const std::vector<fs::path>& paths, const std::stop_token& stop, std::optional<dev_t> drive) {
    Incoming incoming;
    for (const fs::path& path : paths) {
        add(incoming, path, -1, drive);
    }
    std::size_t next = 0;
    while (next < incoming.entries.size() && !stop.stop_requested()) {
        if (!incoming.entries[next].folder) {
            ++next;
            continue;
        }
        std::error_code error;
        const std::vector<fs::path> inner = paths_in(incoming.entries[next].path, error);
        if (error) {
            // A folder whose listing fails halfway is left out whole, not added in part and named unreadable. What
            // was added before keeps its place in the list; the entry now at this index is looked at next.
            incoming.left_out.append(incoming.entries[next].name);
            incoming.entries.erase(incoming.entries.begin() + static_cast<std::ptrdiff_t>(next));
            continue;
        }
        for (const fs::path& path : inner) {
            if (stop.stop_requested()) {
                return incoming;
            }
            add(incoming, path, static_cast<int>(next), drive);
        }
        ++next;
    }
    return incoming;
}

} // namespace tidystick
