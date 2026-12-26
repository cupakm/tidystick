// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tidystick's own folders in a drive's top folder while it copies, and what an interrupted run leaves of them
// (docs/design/core-write.md says why they are). Every function here throws: Refusal, or the file system's own errors.
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace tidystick {

// Whether an entry of the top folder is TIDYSTK.TMP, the copy that a run of 1.2.4 or before left there.
[[nodiscard]] bool is_unfinished_copy(const std::filesystem::path& entry);

// Whether an entry of the top folder is that or one of the folders below: never listed. A folder of such a name that
// holds something else is the user's.
[[nodiscard]] bool is_left_by_copying(const std::filesystem::path& entry);

// Whether that holds something the next write has to finish or to clear away.
[[nodiscard]] bool is_work_left_by_copying(const std::filesystem::path& entry);

// The folder a file is copied in until it is whole. A rename out of it takes the old name off the drive before the new one
// is there, so that no pull leaves a file under two names on the same clusters.
class CopyFolder {
public:
    explicit CopyFolder(const std::filesystem::path& root);

    // Not when a folder of the user's has it.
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
    // On the drive when it returns.
    void mark_whole() const;
    // Whole no more first: a pull amid the removal leaves what the next run removes.
    void remove() const;

private:
    void set_mark(std::int64_t time) const;

    std::filesystem::path m_folder;
    std::filesystem::path m_mark;
};

// Those an interrupted run left whole.
[[nodiscard]] std::vector<RescueFolder> whole_rescue_folders(const std::filesystem::path& root);

// What of an interrupted copying is worth nothing: the copy folder and the rescue folders that are not whole. How many
// clusters the files in them take, and their removal.
[[nodiscard]] std::uintmax_t clusters_of_worthless_copies(const std::filesystem::path& root, std::uintmax_t cluster_bytes);
void remove_worthless_copies(const std::filesystem::path& root);

// Whether a file at its place is the one that a rescue folder holds, or an empty one that a pull left of it: the rescued
// one then takes its place.
[[nodiscard]] bool gives_way_to(const std::filesystem::path& at_its_place, const std::filesystem::path& rescued);

} // namespace tidystick
