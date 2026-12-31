// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "set_order.h"

#include "copy_folders.h"
#include "drive_names.h"
#include "error.h"
#include "pull_safe.h"

#include <QFile>
#include <QString>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <format>
#include <set>
#include <span>
#include <system_error>
#include <unordered_map>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

constexpr long fat_magic = 0x4d44;
constexpr long exfat_magic = 0x2011bab0;
// exFAT on Linux looks for a free cluster in the bitmap's words of 64, from the one it starts in, there without those before
// its start, and never comes back to them (exfat_find_free_bitmap in fs/exfat/balloc.c, up to 7.0 at least).
constexpr std::uintmax_t most_clusters_not_found = 63;
// Plugs, folders that fill holes: the prefix and two digits.
constexpr std::string_view plug_prefix = "TIDYST";
constexpr std::size_t plug_digits = 2;
constexpr int most_plugs = 100;
// A directory slot is 32 bytes; how many characters a slot holds is fewest_characters_a_slot in set_order.h.
constexpr std::uintmax_t slot_bytes = 32;
constexpr std::uintmax_t most_slots_beside_the_name = 2;
// Below this many clusters a FAT drive is FAT12 or FAT16, whose top folder cannot grow (fatgen103, "FAT Type
// Determination").
constexpr std::uintmax_t fewest_fat32_clusters = 65525;
// The two work folders, and the folder itself where its entries come back longer (a short name in lower case).
constexpr std::uintmax_t folders_that_grow = 3;

struct stat status_of(const fs::path& path) {
    struct stat status{};
    if (stat(path.c_str(), &status) != 0) {
        throw fs::filesystem_error("stat", path, std::error_code(errno, std::generic_category()));
    }
    return status;
}

std::uintmax_t slots_of(const std::string& name) {
    return static_cast<std::uintmax_t>(QFile::decodeName(name.c_str()).size()) / fewest_characters_a_slot + 1;
}

bool is_of(const fs::path& folder, long magic) {
    struct statfs system{};
    return statfs(folder.c_str(), &system) == 0 && system.f_type == magic;
}

struct statvfs space_of(const fs::path& folder) {
    struct statvfs system{};
    if (statvfs(folder.c_str(), &system) != 0) {
        throw fs::filesystem_error("statvfs", folder, std::error_code(errno, std::generic_category()));
    }
    return system;
}

void move_all(std::span<const std::string> names, const fs::path& from, const fs::path& to) {
    for (const std::string& name : names) {
        move_entry(from / name, to / name);
    }
}

// As names are compared on the drive: without case.
bool same_name(std::string_view left, std::string_view right) {
    return name_key(QString::fromUtf8(left)) == name_key(QString::fromUtf8(right));
}

bool contains_name(const Names& names, std::string_view name) {
    return std::ranges::any_of(names, [name](const std::string& other) { return same_name(other, name); });
}

std::string plug_name(int number) {
    return std::format("{}{:0{}}", plug_prefix, number, plug_digits);
}

// Removes the plugs, not the user's folders of such a name; rmdir takes no file and no folder that holds something.
void remove_plugs(const fs::path& folder, const Names& users) {
    for (const std::string& name : names_in(folder)) {
        if (is_plug(name) && !contains_name(users, name)) {
            rmdir((folder / name).c_str());
        }
    }
}

// Beside a work folder: what bring_back() removes.
bool is_ours(const fs::path& path) {
    const std::string name = path.filename().string();
    return is_own_name(name, first_work_folder) || is_own_name(name, second_work_folder) || (is_plug(name) && fs::is_directory(path) && fs::is_empty(path));
}

void move_back_at_once(const Names& names, const fs::path& from, const fs::path& to) {
    move_all(names, from, to);
}

// How many of the names, from the first on, the directory holds in their order.
std::size_t count_in_order(std::span<const std::string> names, const Names& directory) {
    std::unordered_map<std::string_view, std::size_t> places;
    for (std::size_t place = 0; place < directory.size(); ++place) {
        places.emplace(directory[place], place + 1);
    }
    std::size_t last_place = 0;
    std::size_t count = 0;
    for (const std::string& name : names) {
        const auto found = places.find(name);
        if (found == places.end() || found->second < last_place) {
            break;
        }
        last_place = found->second;
        ++count;
    }
    return count;
}

// Moves the entries in growing batches; from the first on that landed before its forerunner, in a hole that one was too
// long for, they are taken back and the hole is plugged.
void move_with_plugs(const Names& names, const fs::path& from, const fs::path& to) {
    const std::span<const std::string> all(names);
    int plug = 0;
    std::size_t placed = 0;
    std::size_t batch = 1;
    while (placed < all.size()) {
        const std::size_t end = std::min(placed + batch, all.size());
        move_all(all.subspan(placed, end - placed), from, to);
        const std::size_t in_order = count_in_order(all.first(end), names_in(to));
        if (in_order == end) {
            flush_drive(to);
            placed = end;
            batch *= 2;
            continue;
        }
        move_all(all.subspan(in_order, end - in_order), to, from);
        while (plug < most_plugs && contains_name(names, plug_name(plug))) {
            ++plug;
        }
        if (plug == most_plugs) {
            throw Refusal({ErrorKind::order_not_set, path_from_top(drive_root(to), to)});
        }
        fs::create_directory(to / plug_name(plug++));
        flush_drive(to);
        placed = in_order;
        batch = 1;
    }
}

// A file of a work folder's name would make every rename of the order fail as a change.
void refuse_file_in_place_of(const fs::path& work_folder) {
    if (fs::exists(work_folder) && !fs::is_directory(work_folder)) {
        throw Refusal({ErrorKind::work_folder_name, path_from_top(drive_root(work_folder.parent_path()), work_folder)});
    }
}

// A rename between folders is not atomic on vfat, so each phase of renames is written back before the next one
// starts: a pull in between finds the drive as of the last whole phase, not half a rename.
void write_order(const fs::path& folder, const Names& wanted,
                 void (*move_back)(const Names&, const fs::path&, const fs::path&)) {
    const fs::path first = folder / first_work_folder;
    const fs::path second = folder / second_work_folder;
    // Both before the first rename, not the second one after the entries have moved.
    refuse_file_in_place_of(first);
    refuse_file_in_place_of(second);
    fs::create_directory(first);
    move_all(wanted, folder, first);
    flush_drive(folder);
    fs::create_directory(second);
    move_all(wanted, first, second);
    flush_drive(folder);
    // The first folder may lie in a hole before the second; made anew, it plugs that hole until the entries are back.
    fs::remove(first);
    fs::create_directory(first);
    move_back(wanted, second, folder);
    flush_drive(folder);
    // The plugs first: they are there only beside a work folder, where bring_back finds them.
    remove_plugs(folder, wanted);
    fs::remove(second);
    fs::remove(first);
}

} // namespace

bool is_own_name(std::string_view name, std::string_view own) {
    const auto ascii_lower = [](char letter) {
        return letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter - 'A' + 'a') : letter;
    };
    return std::ranges::equal(name, own, {}, ascii_lower, ascii_lower);
}

bool has_work_folder(const fs::path& folder) {
    return fs::is_directory(folder / first_work_folder) || fs::is_directory(folder / second_work_folder);
}

Names names_in(const fs::path& folder) {
    Names names;
    for (const fs::directory_entry& entry : fs::directory_iterator(folder)) {
        names.push_back(entry.path().filename().string());
    }
    return names;
}

Names names_to_order(const fs::path& folder) {
    Names names = names_in(folder);
    const auto left = [&folder](const std::string& name) { return is_left_by_copying(folder / name); };
    // Names of ours are looked at first: in any other folder they are the user's.
    if (std::ranges::any_of(names, left) && drive_root(folder) == folder) {
        std::erase_if(names, left);
    }
    return names;
}

bool is_plug(std::string_view name) {
    return name.size() == plug_prefix.size() + plug_digits && name.starts_with(plug_prefix) &&
           name.substr(plug_prefix.size()).find_first_not_of("0123456789") == std::string_view::npos;
}

bool is_fat(const fs::path& folder) {
    return is_of(folder, fat_magic);
}

bool is_exfat(const fs::path& folder) {
    return is_of(folder, exfat_magic);
}

std::uintmax_t clusters_not_found(const fs::path& folder) {
    return is_exfat(folder) ? most_clusters_not_found : 0;
}

void move_entry(const fs::path& from, const fs::path& to) {
    if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) != 0) {
        throw fs::filesystem_error("rename", from, to, std::error_code(errno, std::generic_category()));
    }
}

void make_work_folder(const fs::path& folder, std::string_view name) {
    const fs::path work = folder / name;
    refuse_file_in_place_of(work);
    static_cast<void>(make_folder(work));
}

std::string path_from_top(const fs::path& top, const fs::path& path) {
    if (path.lexically_normal() == top.lexically_normal()) {
        return {};
    }
    return fs::relative(path, top).string();
}

dev_t device_of(const fs::path& path) {
    return status_of(path).st_dev;
}

fs::path drive_root(fs::path path) {
    while (path.has_relative_path() && device_of(path.parent_path()) == device_of(path)) {
        path = path.parent_path();
    }
    return path;
}

void bring_back(const fs::path& folder, const Names& users, TakenName taken_name) {
    if (!has_work_folder(folder)) {
        return;
    }
    std::string taken;
    const auto entries = taken_name == TakenName::rename ? entries_brought_back(folder)
                                                         : std::vector<std::pair<std::string, fs::path>>();
    remove_plugs(folder, users);
    for (const auto& [name, path] : entries) {
        if (path.parent_path() != folder) {
            try {
                move_entry(path, folder / name);
            } catch (const fs::filesystem_error& error) {
                if (error.code() != std::errc::file_exists) {
                    throw;
                }
                // It stays in the work folder, as in the loop below.
                taken = path_from_top(drive_root(folder), path);
            }
        }
    }
    for (const char* work_name : {first_work_folder, second_work_folder}) {
        const fs::path work = folder / work_name;
        if (!fs::is_directory(work)) {
            continue;
        }
        bool empty = true;
        for (const std::string& name : names_in(work)) {
            try {
                move_entry(work / name, folder / name);
            } catch (const fs::filesystem_error& error) {
                if (error.code() != std::errc::file_exists) {
                    throw;
                }
                empty = false;
                // Where it is now, from the top: the message says what to rename.
                taken = path_from_top(drive_root(folder), work / name);
            }
        }
        if (empty) {
            fs::remove(work);
        }
    }
    flush_drive(folder);
    if (!taken.empty()) {
        throw Refusal({ErrorKind::name_taken, taken});
    }
}

std::vector<std::pair<std::string, fs::path>> entries_brought_back(const fs::path& folder) {
    const bool interrupted = has_work_folder(folder);
    std::vector<std::pair<std::string, fs::path>> entries;
    std::set<QString> keys;
    for (const std::string& name : names_in(folder)) {
        if (!interrupted || !is_ours(folder / name)) {
            entries.emplace_back(name, folder / name);
            keys.insert(name_key(name));
        }
    }
    for (const char* work_name : {first_work_folder, second_work_folder}) {
        const fs::path work = folder / work_name;
        if (!fs::is_directory(work)) {
            continue;
        }
        for (const std::string& name : names_in(work)) {
            const QString old = QFile::decodeName(name.c_str());
            const QString free = free_name(old, fs::is_directory(work / name), [&keys](const QString& candidate) {
                return keys.contains(name_key(candidate));
            });
            keys.insert(name_key(free));
            // Its own bytes where it keeps its name.
            entries.emplace_back(free == old ? name : QFile::encodeName(free).toStdString(), work / name);
        }
    }
    return entries;
}

std::uintmax_t clusters_of(std::uintmax_t bytes, std::uintmax_t cluster_bytes) {
    return (bytes + cluster_bytes - 1) / cluster_bytes;
}

std::uintmax_t clusters_of_folder(const Names& names, std::uintmax_t cluster_bytes) {
    std::uintmax_t slot_count = most_slots_beside_the_name;
    for (const std::string& name : names) {
        slot_count += slots_of(name) + most_slots_beside_the_name;
    }
    return clusters_of(slot_count * slot_bytes, cluster_bytes);
}

std::uintmax_t clusters_to_order(const Names& names, std::uintmax_t cluster_bytes) {
    return clusters_of_folder(names, cluster_bytes) * folders_that_grow;
}

std::optional<std::uintmax_t> fixed_slots_of(const fs::path& folder) {
    if (!is_fat(folder) || space_of(folder).f_blocks >= fewest_fat32_clusters || drive_root(folder) != folder) {
        return std::nullopt;
    }
    return static_cast<std::uintmax_t>(status_of(folder).st_size) / slot_bytes;
}

std::uintmax_t slots_in_a_top_folder(const Names& names, std::uintmax_t extra_slots) {
    std::uintmax_t slot_count = slots_of_the_rest + extra_slots;
    for (const std::string& name : names) {
        slot_count += slots_of(name) + 1;
    }
    return slot_count;
}

void check_fixed_slots(const fs::path& folder, const Names& names, std::uintmax_t extra_slots) {
    const std::optional<std::uintmax_t> fixed = fixed_slots_of(folder);
    if (fixed && slots_in_a_top_folder(names, extra_slots) > *fixed) {
        throw Refusal({ErrorKind::too_many_files});
    }
}

void set_order(const fs::path& folder, const Names& wanted) {
    // What of ours stays there meanwhile.
    const std::uintmax_t slots_of_ours = (names_in(folder).size() - names_to_order(folder).size()) * slots_of_a_name_of_ours;
    check_fixed_slots(folder, wanted, slots_of_ours);
    const struct statvfs system = space_of(folder);
    const std::uintmax_t not_found = clusters_not_found(folder);
    if (system.f_bavail < clusters_to_order(wanted, system.f_frsize) + not_found) {
        throw Refusal({ErrorKind::no_space_to_order});
    }
    try {
        write_order(folder, wanted, move_back_at_once);
        // An entry that cannot move (a volume label) leaves a hole before it that a short name fills out of order.
        if (names_to_order(folder) != wanted) {
            // The plugs are folders, a whole cluster and one 8.3 slot each: refused before the plug pass starts, not
            // halfway through it. The reservation is the worst case (most_plugs) on purpose: a pass that runs out of
            // space halfway may leave entries in the work folders, to be finished only by the next run.
            const struct statvfs again = space_of(folder);
            if (again.f_bavail < clusters_to_order(wanted, again.f_frsize) + most_plugs + not_found) {
                throw Refusal({ErrorKind::no_space_to_order});
            }
            check_fixed_slots(folder, wanted, most_plugs + slots_of_ours);
            write_order(folder, wanted, move_with_plugs);
        }
    } catch (const std::exception&) {
        try {
            bring_back(folder, wanted);
        } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): the first error is the one to report
        }
        throw;
    }
    if (names_to_order(folder) != wanted) {
        throw Refusal({ErrorKind::order_not_set, path_from_top(drive_root(folder), folder)});
    }
}

} // namespace tidystick
