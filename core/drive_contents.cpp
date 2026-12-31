// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_contents.h"

#include "copy_folders.h"
#include "drive_lock.h"
#include "drive_names.h"
#include "set_order.h"

#include <QFile>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <map>
#include <set>
#include <system_error>

#include <sys/stat.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

class Reading {
public:
    Reading(const fs::path& root, const std::stop_token& stop, bool skip_unreadable)
        : m_stop(stop), m_skip_unreadable(skip_unreadable), m_rescue_folders(whole_rescue_folders(root)) {
        m_contents.device = device_of(root);
        m_contents.top_slots = fixed_slots_of(root);
        m_contents.clusters_not_found = clusters_not_found(root);
        m_contents.entries.push_back({.folder = true});
        m_folders.push_back(root);
        for (std::size_t entry = 0; entry < m_contents.entries.size(); ++entry) {
            if (!m_folders[entry].empty()) {
                read_folder_or_skip(static_cast<int>(entry));
            }
        }
    }

    DriveContents take() { return std::move(m_contents); }

private:
    void read_folder_or_skip(int folder) {
        try {
            read_folder(folder);
        } catch (const fs::filesystem_error& error) {
            // Only a folder somebody else owns is skipped; the top folder and every other fault (the drive gone, an
            // I/O error) end the reading.
            if (!m_skip_unreadable || folder == top_entry || error.code() != std::errc::permission_denied) {
                throw;
            }
            ++m_contents.unreadable_folders;
        }
    }

    void read_folder(int folder) {
        const fs::path path = m_folders[static_cast<std::size_t>(folder)];
        m_contents.unfinished = m_contents.unfinished || has_work_folder(path);
        const bool only_rescued = is_rescued(m_contents, folder);
        auto rescued = only_rescued ? std::map<QString, Rescued>() : rescued_in(folder);
        std::set<QString> keys;
        for (const auto& [name, place] : entries_brought_back(path)) {
            if (folder == top_entry && is_left_by_copying(place)) {
                m_contents.unfinished = m_contents.unfinished || is_work_left_by_copying(place);
                continue;
            }
            if (only_rescued && is_folder_mark(place)) {
                continue;
            }
            const QString key = name_key(name);
            keys.insert(key);
            const auto kept = rescued.find(key);
            if (kept != rescued.end() && gives_way_to(place, kept->second.place)) {
                add(folder, name, kept->second.place);
                rescued.erase(kept);
            } else {
                // Both folders are one: what is in the rescued one is listed with this one's entries.
                if (kept != rescued.end() && fs::is_directory(place) && fs::is_directory(kept->second.place)) {
                    rescued.erase(kept);
                }
                add(folder, name, place);
            }
        }
        for (const auto& [key, kept] : rescued) {
            const auto& [name, place] = kept;
            const QString free = free_name(QFile::decodeName(name.c_str()), fs::is_directory(place),
                                           [&keys](const QString& candidate) { return keys.contains(name_key(candidate)); });
            keys.insert(name_key(free));
            add(folder, QFile::encodeName(free).toStdString(), place);
        }
    }

    struct Rescued {
        std::string name;
        fs::path place;
    };
    // What the rescue folders hold of the folder, by what the drive takes for one name.
    [[nodiscard]] std::map<QString, Rescued> rescued_in(int folder) const {
        std::map<QString, Rescued> found;
        for (const RescueFolder& rescue : m_rescue_folders) {
            const fs::path inner = folder == top_entry ? rescue.path() : rescue.path() / path_of(m_contents, folder);
            if (!fs::is_directory(inner)) {
                continue;
            }
            for (const std::string& name : names_in(inner)) {
                if (!is_folder_mark(inner / name)) {
                    found.emplace(name_key(name), Rescued{.name = name, .place = inner / name});
                }
            }
        }
        return found;
    }

    void add(int parent, const std::string& name, const fs::path& path) {
        stop_if_asked(m_stop);
        struct stat status{};
        if (lstat(path.c_str(), &status) != 0) {
            const std::error_code error(errno, std::generic_category());
            refuse_damage(parent, name, path, error);
            throw fs::filesystem_error("stat", path, error);
        }
        const bool folder = S_ISDIR(status.st_mode);
        // An entry with another drive mounted on it is not part of this one.
        const bool other_drive = status.st_dev != m_contents.device;
        const int entry = static_cast<int>(m_contents.entries.size());
        m_contents.entries.push_back({.name = name,
                                      .folder = folder,
                                      .size = folder ? 0 : static_cast<std::uintmax_t>(status.st_size),
                                      .modified = status.st_mtim.tv_sec,
                                      .parent = parent,
                                      .other_drive = other_drive,
                                      .left_at = left_at(parent, name, path)});
        m_contents.entries[static_cast<std::size_t>(parent)].children.push_back(entry);
        m_folders.push_back(folder && !other_drive ? path : fs::path());
    }

    // Empty for an entry in its place.
    [[nodiscard]] std::string left_at(int parent, const std::string& name, const fs::path& path) const {
        const fs::path place = path.lexically_relative(m_folders[static_cast<std::size_t>(parent)]);
        return place == name ? std::string() : place.string();
    }

    // A damaged drive answers the same at every reading, so what is damaged is named.
    void refuse_damage(int parent, const std::string& name, const fs::path& path, const std::error_code& error) const {
        const fs::path folder = path_of(m_contents, parent);
        // The system never lets a folder be in itself, so a folder that holds one above it ends the reading at once.
        if (error == std::errc::too_many_symbolic_link_levels) {
            throw Refusal({ErrorKind::damaged_folder, folder.string()});
        }
        // exFAT lists a long name with half a character in it, and finds nothing under what it lists. An entry that is
        // listed no more, or found now, was changed by another program.
        struct stat status{};
        if (error == std::errc::no_such_file_or_directory &&
            std::ranges::contains(names_in(path.parent_path()), path.filename().string()) &&
            lstat(path.c_str(), &status) != 0 && errno == ENOENT) {
            throw Refusal({ErrorKind::damaged_name, (folder / name).string()});
        }
    }

    const std::stop_token& m_stop;
    bool m_skip_unreadable;
    std::vector<RescueFolder> m_rescue_folders;
    DriveContents m_contents;
    // Beside each entry: the folder to read it from, empty when there is nothing to read.
    std::vector<fs::path> m_folders;
};

// From the top folder down to the entry, each step by what `step_of` says of it.
template <typename StepOf>
fs::path joined_path(const DriveContents& contents, int entry, StepOf step_of) {
    fs::path path;
    for (int at = entry; at != top_entry; at = contents.entries[static_cast<std::size_t>(at)].parent) {
        const fs::path step = step_of(contents.entries[static_cast<std::size_t>(at)]);
        path = path.empty() ? step : step / path;
    }
    return path;
}

} // namespace

DriveContents read_contents(const fs::path& root, const std::stop_token& stop, bool skip_unreadable) {
    return Reading(root, stop, skip_unreadable).take();
}

Leftovers leftovers_on(const fs::path& root, const DriveContents& contents) {
    if (!contents.unfinished) {
        return {};
    }
    Leftovers leftovers{.file_sizes = sizes_of_worthless_copies(root)};
    for (std::size_t at = 0; at < contents.entries.size(); ++at) {
        const DriveEntry& listed = contents.entries[at];
        const int entry = static_cast<int>(at);
        if (listed.folder) {
            if (!listed.other_drive && has_work_folder(root / readable_path_of(contents, entry))) {
                leftovers.with_work_folder.insert(entry);
                leftovers.out_of_order.insert(entry);
            }
        } else if (is_rescued(contents, entry)) {
            const fs::path place = root / place_of_rescued(contents, entry);
            const bool goes = gives_way_to(place, root / readable_path_of(contents, entry));
            leftovers.rescued.emplace(entry, goes ? fs::file_size(place) : 0);
            leftovers.out_of_order.insert(listed.parent);
        }
    }
    if (is_unfinished_copy(root / unfinished_copy)) {
        leftovers.unfinished_copy = {.size = fs::file_size(root / unfinished_copy)};
    }
    return leftovers;
}

std::expected<DriveReading, Error> read_drive(const fs::path& root, const std::stop_token& stop) {
    try {
        const fs::path real = checked_folder(root);
        DriveContents contents = read_contents(real, stop);
        Leftovers leftovers = leftovers_on(real, contents);
        return DriveReading{.contents = std::move(contents), .leftovers = std::move(leftovers)};
    } catch (const std::exception&) {
        return std::unexpected(error_of_current_exception());
    }
}

fs::path path_of(const DriveContents& contents, int entry) {
    return joined_path(contents, entry, [](const DriveEntry& step) { return step.name; });
}

fs::path readable_path_of(const DriveContents& contents, int entry) {
    return joined_path(contents, entry, [](const DriveEntry& step) { return step.left_at.empty() ? step.name : step.left_at; });
}

bool is_rescued(const DriveContents& contents, int entry) {
    const fs::path path = readable_path_of(contents, entry).lexically_normal();
    return !path.empty() && std::ranges::contains(rescue_folders, *path.begin()) &&
           *path.begin() != *path_of(contents, entry).begin();
}

fs::path place_of_rescued(const DriveContents& contents, int entry) {
    const auto listed = [&contents](int at) -> const DriveEntry& { return contents.entries.at(static_cast<std::size_t>(at)); };
    fs::path inner = listed(entry).name;
    int folder = listed(entry).parent;
    for (; folder != top_entry && is_rescued(contents, folder); folder = listed(folder).parent) {
        inner = fs::path(listed(folder).name) / inner;
    }
    return readable_path_of(contents, folder) / inner;
}

} // namespace tidystick
