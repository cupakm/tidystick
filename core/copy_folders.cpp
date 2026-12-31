// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "copy_folders.h"

#include "drive_contents.h"
#include "error.h"
#include "open_file.h"
#include "pull_safe.h"
#include "set_order.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

// The mark's time tells whether a rescue folder is whole: 2000-01-01 or 2020-01-01, and which it is by 2010-01-01, as FAT
// keeps local times and may be read in another time zone.
constexpr std::int64_t time_of_not_whole = 946684800;
constexpr std::int64_t time_of_whole = 1577836800;
constexpr std::int64_t time_between = 1262304000;
constexpr std::size_t compared_at_once = std::size_t{1} << 20U;

std::optional<struct stat> status_at(const fs::path& path) {
    struct stat status{};
    return lstat(path.c_str(), &status) == 0 ? std::optional(status) : std::nullopt;
}

std::optional<struct stat> status_of_file(const fs::path& path) {
    const auto status = status_at(path);
    return status && S_ISREG(status->st_mode) ? status : std::nullopt;
}

bool is_folder(const fs::path& path) {
    const auto status = status_at(path);
    return status && S_ISDIR(status->st_mode);
}

// Whether another drive than that one is mounted on the entry: it is then none of ours, whatever it holds.
bool is_on_other_drive(const fs::path& entry, dev_t device) {
    const auto status = status_at(entry);
    return status && status->st_dev != device;
}

bool is_folder_of_this_drive(const fs::path& path) {
    return is_folder(path) && !is_on_other_drive(path, device_of(path.parent_path()));
}

bool is_mark(const fs::path& path) {
    const auto status = status_of_file(path);
    return status && status->st_size == 0;
}

bool is_mark_of_whole(const fs::path& path) {
    const auto status = status_of_file(path);
    return status && status->st_size == 0 && status->st_mtim.tv_sec > time_between;
}

void set_time(const fs::path& mark, std::int64_t time) {
    const std::array<timespec, 2> times{timespec{.tv_sec = time, .tv_nsec = 0}, timespec{.tv_sec = time, .tv_nsec = 0}};
    if (utimensat(AT_FDCWD, mark.c_str(), times.data(), 0) != 0) {
        throw last_error("set time");
    }
}

// Of a folder that is not whole.
void make_mark(const fs::path& path) {
    OpenFile mark(path, O_WRONLY | O_CREAT | O_EXCL);
    if (!mark.is_open()) {
        throw last_error("create");
    }
    mark.close_checked();
    set_time(path, time_of_not_whole);
}

// Once a mark's time has changed, this writes the mark's sector of its folder first and waits for it, then the rest: what
// happened to a file beside it is in the same sector.
void sync(const fs::path& path) {
    const OpenFile file(path, O_RDONLY);
    if (!file.is_open() || fsync(file.get()) != 0) {
        throw last_error("write back");
    }
}

// Folders before what is in them; of one that another drive is mounted on only itself.
std::vector<fs::directory_entry> all_in(const fs::path& folder) {
    const dev_t device = device_of(folder);
    std::vector<fs::directory_entry> found;
    for (fs::recursive_directory_iterator entry(folder); entry != fs::recursive_directory_iterator(); ++entry) {
        if (is_on_other_drive(entry->path(), device)) {
            entry.disable_recursion_pending();
        }
        found.push_back(*entry);
    }
    return found;
}

// Removes it with all in it, the mark after the rest. On exFAT a pull amid the writing of a name can leave a part of it that
// no listing shows and no call removes, and the folder with it: it stays with its mark, to be used again.
void remove_ours(const fs::path& folder) {
    const fs::path mark = folder / folder_mark;
    Removals removals;
    if (!remove_all_in(folder, removals, mark)) {
        return;
    }
    removals.write_back();
    try {
        if (status_at(mark)) {
            removals.remove(mark, false);
        }
        removals.remove(folder, true);
    } catch (const std::system_error& error) {
        if (error.code() != std::errc::directory_not_empty) {
            throw;
        }
        make_mark(mark);
    }
}

// It holds two files at most, the copy and the mark. A folder called like one of them is the user's, with all in it.
bool is_copy_folder(const fs::path& path) {
    return is_folder_of_this_drive(path) && std::ranges::all_of(names_in(path), [&path](const std::string& name) {
        const fs::path entry = path / name;
        return !is_on_other_drive(entry, device_of(path)) && (is_unfinished_copy(entry) || is_folder_mark(entry));
    });
}

// More than a mark or folders without a file: nothing is lost with those.
bool holds_a_copy(const fs::path& folder) {
    return std::ranges::any_of(all_in(folder), [](const fs::directory_entry& entry) {
        return !entry.is_directory() && !is_folder_mark(entry.path());
    });
}

// By its mark, whatever else it holds.
bool is_marked_for_rescue(const fs::path& path) {
    return is_folder_of_this_drive(path) && (is_mark(path / folder_mark) || fs::is_empty(path));
}

// Whether an entry of a rescue folder that is not whole is worth nothing: a folder, a mark, what filled the clusters of
// TIDYSTK.TMP, or a copy. A copy has its file at the same path below one of `tops`, and is never longer; its bytes tell
// nothing, as a pull may leave anything in it. Any other file is the user's.
bool is_worthless(const fs::path& entry, const fs::path& folder, const std::vector<fs::path>& tops) {
    const dev_t device = device_of(folder);
    if (is_on_other_drive(entry, device)) {
        return false;
    }
    if (is_folder(entry) || is_folder_mark(entry)) {
        return true;
    }
    const auto status = status_of_file(entry);
    if (!status) {
        return false;
    }
    const fs::path place = entry.lexically_relative(folder);
    return is_own_name(place.string(), unfinished_copy) || std::ranges::any_of(tops, [&](const fs::path& top) {
               const auto original = status_of_file(top / place);
               return original && original->st_dev == device && original->st_size >= status->st_size;
           });
}

// The files of one that is whole are listed at their places. One that is not is hidden and goes, so nothing of the user's
// may be in it: the folder is then the user's.
bool is_rescue_folder(const fs::path& path) {
    if (!is_marked_for_rescue(path)) {
        return false;
    }
    if (is_mark_of_whole(path / folder_mark)) {
        return true;
    }
    // Once the old files go, the copies in the other rescue folder are all there is of them.
    std::vector<fs::path> tops{path.parent_path()};
    for (const char* name : rescue_folders) {
        const fs::path other = path.parent_path() / name;
        if (is_marked_for_rescue(other) && is_mark_of_whole(other / folder_mark)) {
            // A file of this folder was rescued into that one: this one had been listed, as the user's.
            if (is_folder(other / path.filename())) {
                return false;
            }
            tops.push_back(other);
        }
    }
    return std::ranges::all_of(all_in(path), [&](const fs::directory_entry& entry) { return is_worthless(entry.path(), path, tops); });
}

std::vector<fs::path> rescue_folders_on(const fs::path& root) {
    std::vector<fs::path> found;
    for (const char* name : rescue_folders) {
        if (is_rescue_folder(root / name)) {
            found.push_back(root / name);
        }
    }
    return found;
}

void add_file_sizes(const fs::path& folder, std::vector<std::uintmax_t>& sizes) {
    for (const fs::directory_entry& entry : all_in(folder)) {
        if (entry.is_regular_file()) {
            sizes.push_back(entry.file_size());
        }
    }
}

// How much there was; none when it cannot be read.
std::optional<std::size_t> read_whole(const OpenFile& file, off_t from, std::vector<char>& into) {
    std::size_t filled = 0;
    while (filled < into.size()) {
        const ssize_t count = pread(file.get(), &into[filled], into.size() - filled, from + static_cast<off_t>(filled));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            return std::nullopt;
        }
        if (count == 0) {
            break;
        }
        filled += static_cast<std::size_t>(count);
    }
    return filled;
}

// Not when one of them cannot be read: a bad place in a file is no reason to list nothing of the drive.
bool same_content(const fs::path& left, const fs::path& right) {
    const std::array files{OpenFile(left, O_RDONLY), OpenFile(right, O_RDONLY)};
    if (!files[0].is_open() || !files[1].is_open()) {
        return false;
    }
    std::vector<char> one(compared_at_once);
    std::vector<char> other(compared_at_once);
    for (off_t from = 0;; from += static_cast<off_t>(compared_at_once)) {
        const auto count = read_whole(files[0], from, one);
        if (!count || read_whole(files[1], from, other) != count ||
            !std::ranges::equal(std::span(one).first(*count), std::span(other).first(*count))) {
            return false;
        }
        if (*count < one.size()) {
            return true;
        }
    }
}

// A drive that cannot hold a date before 1980 keeps a copy of such a file with 1980-01-01.
bool same_date(std::int64_t left, std::int64_t right) {
    return left == right || (left < earliest_told_time && right < earliest_told_time);
}

} // namespace

bool remove_all_in(const fs::path& folder, Removals& removals, const fs::path& kept) {
    // The parent's: the folder itself may have another drive mounted on it.
    const dev_t device = device_of(folder.parent_path());
    bool all = true;
    for (const fs::directory_entry& entry : all_in(folder) | std::views::reverse) {
        if (entry.path() == kept) {
            continue;
        }
        if (is_on_other_drive(entry.path(), device)) {
            all = false;
            continue;
        }
        try {
            removals.remove(entry.path(), entry.is_directory());
        } catch (const std::system_error& error) {
            if (error.code() != std::errc::directory_not_empty) {
                throw;
            }
            all = false;
        }
    }
    return all;
}

bool is_unfinished_copy(const fs::path& entry) {
    return is_own_name(entry.filename().string(), unfinished_copy) && status_of_file(entry).has_value();
}

bool contains_own_name(const Names& names, std::string_view own) {
    return std::ranges::any_of(names, [own](const std::string& name) { return is_own_name(name, own); });
}

bool is_folder_mark(const fs::path& entry) {
    return is_own_name(entry.filename().string(), folder_mark) && is_mark(entry);
}

bool is_left_by_copying(const fs::path& entry) {
    const std::string name = entry.filename().string();
    return is_unfinished_copy(entry) || (is_own_name(name, copy_folder) && is_copy_folder(entry)) ||
           (std::ranges::any_of(rescue_folders, [&name](const char* own) { return is_own_name(name, own); }) &&
            is_rescue_folder(entry));
}

bool is_work_left_by_copying(const fs::path& entry) {
    return is_unfinished_copy(entry) || (is_left_by_copying(entry) && holds_a_copy(entry));
}

CopyFolder::CopyFolder(const fs::path& root)
    : m_folder(root / copy_folder), m_file(m_folder / unfinished_copy), m_mark(m_folder / folder_mark) {}

bool CopyFolder::can_have_its_name() const {
    return !status_at(m_folder) || is_copy_folder(m_folder);
}

void CopyFolder::check_name() const {
    if (!can_have_its_name()) {
        throw Refusal({ErrorKind::name_needed, copy_folder});
    }
}

void CopyFolder::make() const {
    check_name();
    if (!status_at(m_mark)) {
        static_cast<void>(make_folder(m_folder));
        make_mark(m_mark);
    }
}

void CopyFolder::hand_over(const fs::path& to) const {
    move_entry(m_file, to);
    if (utimensat(AT_FDCWD, m_mark.c_str(), nullptr, 0) != 0) {
        throw last_error("set time");
    }
    sync(m_mark);
}

void CopyFolder::remove() const {
    if (is_copy_folder(m_folder)) {
        remove_ours(m_folder);
    }
}

RescueFolder::RescueFolder(fs::path folder) : m_folder(std::move(folder)), m_mark(m_folder / folder_mark) {}

bool RescueFolder::make() const {
    if (!make_folder(m_folder) && (!is_rescue_folder(m_folder) || is_whole())) {
        return false;
    }
    if (!status_at(m_mark)) {
        make_mark(m_mark);
    }
    set_mark(time_of_not_whole);
    return true;
}

void RescueFolder::make_folders_for(const fs::path& file) const {
    fs::path folder = m_folder;
    for (const fs::path& name : file.parent_path()) {
        folder /= name;
        if (make_folder(folder) || !status_at(folder / folder_mark)) {
            make_mark(folder / folder_mark);
        }
    }
}

bool RescueFolder::is_whole() const {
    return is_mark_of_whole(m_mark);
}

std::optional<fs::path> RescueFolder::other_drive_inside() const {
    const dev_t device = device_of(m_folder);
    for (const fs::directory_entry& entry : all_in(m_folder)) {
        if (is_on_other_drive(entry.path(), device)) {
            return entry.path();
        }
    }
    return std::nullopt;
}

void RescueFolder::mark_whole() const {
    set_mark(time_of_whole);
}

void RescueFolder::set_mark(std::int64_t time) const {
    set_time(m_mark, time);
    sync(m_mark);
}

void RescueFolder::remove() const {
    if (is_whole()) {
        set_mark(time_of_not_whole);
    }
    remove_ours(m_folder);
}

std::vector<RescueFolder> whole_rescue_folders(const fs::path& root) {
    std::vector<RescueFolder> whole;
    for (const fs::path& path : rescue_folders_on(root)) {
        if (RescueFolder folder(path); folder.is_whole()) {
            whole.push_back(std::move(folder));
        }
    }
    return whole;
}

std::vector<std::uintmax_t> sizes_of_worthless_copies(const fs::path& root) {
    std::vector<std::uintmax_t> sizes;
    if (is_copy_folder(root / copy_folder)) {
        add_file_sizes(root / copy_folder, sizes);
    }
    for (const fs::path& path : rescue_folders_on(root)) {
        if (!RescueFolder(path).is_whole()) {
            add_file_sizes(path, sizes);
        }
    }
    return sizes;
}

void remove_worthless_copies(const fs::path& root, const Names& listed) {
    if (!contains_own_name(listed, copy_folder)) {
        CopyFolder(root).remove();
    }
    for (const fs::path& path : rescue_folders_on(root)) {
        if (const RescueFolder folder(path); !folder.is_whole() && !contains_own_name(listed, path.filename().string())) {
            folder.remove();
        }
    }
}

bool gives_way_to(const fs::path& at_its_place, const fs::path& rescued) {
    const auto old = status_of_file(at_its_place);
    const auto kept = status_of_file(rescued);
    if (!old || !kept) {
        return false;
    }
    return (old->st_size == 0 && kept->st_size > 0) ||
           (old->st_size == kept->st_size && same_date(old->st_mtim.tv_sec, kept->st_mtim.tv_sec) && same_content(at_its_place, rescued));
}

} // namespace tidystick
