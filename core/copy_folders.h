// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tidystick's own folders in a drive's top folder while it copies, and what an interrupted run leaves of them
// (docs/design/core-write.md says why they are). Every function here throws: Refusal, or the file system's own errors.
#pragma once

#include "pull_safe.h"
#include "set_order.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace tidystick {

// Whether an entry of the top folder is TIDYSTK.TMP, the copy that a run of 1.2.4 or before left there.
[[nodiscard]] bool is_unfinished_copy(const std::filesystem::path& entry);

// Whether an entry of one of the folders below is the empty file that marks it; another file or a folder of that name is
// the user's.
[[nodiscard]] bool is_folder_mark(const std::filesystem::path& entry);

// Whether an entry of the top folder is TIDYSTK.TMP or one of the folders below: never listed. A folder of such a name that
// holds something else is the user's, and one that another drive is mounted on or in is not ours to remove.
[[nodiscard]] bool is_left_by_copying(const std::filesystem::path& entry);

// Whether that holds something the next write has to finish or to clear away.
[[nodiscard]] bool is_work_left_by_copying(const std::filesystem::path& entry);

// Removes what is in the folder but the one entry kept, each before the folder it is in; the folder itself stays. What
// another drive is mounted on stays, and a folder that still holds something. False when more than the kept entry stayed.
[[nodiscard]] bool remove_all_in(const std::filesystem::path& folder, Removals& removals, const std::filesystem::path& kept = {});

// The folder a file is copied in until it is whole. A rename out of it takes the old name off the drive before the new one
// is there, so that no pull leaves a file under two names on the same clusters.
class CopyFolder {
public:
    explicit CopyFolder(const std::filesystem::path& root);

    // Not when a file or folder of the user's has it.
    [[nodiscard]] bool can_have_its_name() const;
    // Refuses then.
    void check_name() const;
    // Makes the folder when it is not there.
    void make() const;
    // Where the file is copied to.
    [[nodiscard]] const std::filesystem::path& file() const { return m_file; }
    // Gives the whole file its name; that it left this folder is on the drive when this returns, the name itself not yet.
    void hand_over(const std::filesystem::path& to) const;
    // The folder and what is in it, when it is there and ours.
    void remove() const;

private:
    std::filesystem::path m_folder;
    std::filesystem::path m_file;
    std::filesystem::path m_mark;
};

// A folder that holds files of the drive, each under its own path, while the old ones go because TIDYSTK.TMP is on their
// clusters. Until it is marked whole every old file is still there, and it is worth nothing; from then on it may hold the
// only copy.
class RescueFolder {
public:
    explicit RescueFolder(std::filesystem::path folder);

    // False where the name is taken.
    [[nodiscard]] bool make() const;
    // Those a file goes in, by its path on the drive. Each begins with a mark: so one that is gone can be told by what is
    // left on its clusters.
    void make_folders_for(const std::filesystem::path& file) const;
    [[nodiscard]] const std::filesystem::path& path() const { return m_folder; }
    [[nodiscard]] bool is_whole() const;
    // The first entry in it that another drive is mounted on.
    [[nodiscard]] std::optional<std::filesystem::path> other_drive_inside() const;
    // On the drive when it returns.
    void mark_whole() const;
    // Whole no more first: a pull amid the removal leaves what the next run removes. What another drive is mounted on stays.
    void remove() const;

private:
    void set_mark(std::int64_t time) const;

    std::filesystem::path m_folder;
    std::filesystem::path m_mark;
};

// Those an interrupted run left whole.
[[nodiscard]] std::vector<RescueFolder> whole_rescue_folders(const std::filesystem::path& root);

// What of an interrupted copying is worth nothing: the copy folder and the rescue folders that are not whole. The sizes of
// the files in them, and their removal. A folder of the names listed was the user's when the drive was read, and stays so
// while a write takes files out of it.
[[nodiscard]] std::vector<std::uintmax_t> sizes_of_worthless_copies(const std::filesystem::path& root);
void remove_worthless_copies(const std::filesystem::path& root, const Names& listed);
[[nodiscard]] bool contains_own_name(const Names& names, std::string_view own);

// Whether a file at its place is the one that a rescue folder holds, or an empty one that a pull left of it: the rescued
// one then takes its place.
[[nodiscard]] bool gives_way_to(const std::filesystem::path& at_its_place, const std::filesystem::path& rescued);

} // namespace tidystick
