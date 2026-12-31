// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What a plan does to the drive's space, counted once for the window's text and for the write's refusal: which entries stay
// as they are, which of the deletions make room before anything is copied, and how many clusters it takes. Nothing here
// reads the drive.
#pragma once

#include "drive_contents.h"
#include "drive_names.h"
#include "set_order.h"
#include "write_drive.h"

#include <cstdint>
#include <set>
#include <vector>

namespace tidystick {

// The entries that hang on one, on the top folder by default, it among them, every folder before what is in it. Throws
// std::logic_error when one hangs on itself.
[[nodiscard]] std::vector<int> hung_entries(const DrivePlan& plan, int from = top_entry);

// Where a name in the plan's folder stands, for the drive's rules of a name.
[[nodiscard]] Place place_in(const DrivePlan& plan, int folder, bool is_folder);

// An entry of the drive that keeps its name and its folder.
[[nodiscard]] bool is_in_place(const DriveContents& seen, const DrivePlan& plan, int entry);
[[nodiscard]] bool has_arrivals(const DriveContents& seen, const DrivePlan& plan, int folder);
// Nothing comes, and what stays follows each other as it does now: no order is set there. `out_of_order`: the folders of
// the drive that do not hold their entries as they are listed (Leftovers).
[[nodiscard]] bool keeps_its_order(const DriveContents& seen, const DrivePlan& plan, int folder,
                                   const std::set<int>& out_of_order);
[[nodiscard]] Names names_of(const DrivePlan& plan, int folder);

// Which marked entries go before anything else is written, and which only when what replaces them is in place: those a new
// entry takes the name of, what lies in them, and the folders that something is still to leave. By their places on the
// drive, those in a folder before it.
struct Deletions {
    std::vector<int> first;
    std::vector<int> after;
};
[[nodiscard]] Deletions sorted_deletions(const DriveContents& seen, const DrivePlan& plan);

// What the plan makes of TIDYSTK.TMP where one is.
struct UnfinishedCopyFate {
    // Whatever room there is: a file on its clusters that is kept cannot be copied, or which they are is not known yet.
    bool stays = false;
    // Before all else, as every file on its clusters is deleted with it.
    bool goes_first = false;
    // The files on its clusters that are not: they are copied off them first.
    std::vector<int> to_rescue;
};
[[nodiscard]] UnfinishedCopyFate fate_of_unfinished_copy(const DriveContents& seen, const Deletions& deletions,
                                                         const Leftovers& leftovers);

// The same with the folders in it that are out of order once the files on its clusters were copied off them.
[[nodiscard]] Leftovers once_rescued(const DriveContents& seen, Leftovers leftovers);

// Whether a file of the first deletions goes before the rescued files come back, for its room. What waits in a work folder
// beside it was listed under a name that is free as long as it is there: it goes after that came back.
[[nodiscard]] bool goes_before_the_rescued(const DriveContents& seen, const Leftovers& leftovers, int on_drive);

// It holds two names.
inline constexpr std::uintmax_t clusters_of_the_copy_folder = 1;

// What of a plan has no room, in the order in which the write refuses it.
enum class Lack { none, slots_in_the_top, for_the_rescued, for_the_files, for_the_order };

// In clusters.
struct PlanRoom {
    bool has_new_files = false;
    std::uintmax_t new_files = 0;
    // What they keep once all is written.
    std::uintmax_t new_folders = 0;
    // The most that the write takes beside the new files: the folders that get longer, the copy folder, and setting the
    // order of one folder after the other.
    std::uintmax_t beside_the_files = 0;
    // What makes room before anything is copied, and what goes only once its replacement is on the drive.
    std::uintmax_t left_behind = 0;
    std::uintmax_t deleted_first = 0;
    std::uintmax_t deleted_after = 0;
    // One rescued file after the other comes back by a copy, and then its rescued one goes: for the largest of them, and what
    // makes room before.
    std::uintmax_t for_the_rescued = 0;
    std::uintmax_t made_for_the_rescued = 0;
    // What has to be free beside all that whenever a cluster is taken, for one to be found (clusters_not_found).
    std::uintmax_t not_found = 0;
    // A top folder of fixed size (FAT16) has too few slots.
    bool lacks_slots = false;

    [[nodiscard]] std::uintmax_t needed() const { return with_those_not_found(new_files + beside_the_files); }
    [[nodiscard]] std::uintmax_t made_first() const { return left_behind + deleted_first; }
    // How many have to be free for so many to be taken.
    [[nodiscard]] std::uintmax_t with_those_not_found(std::uintmax_t taken) const { return taken > 0 ? taken + not_found : 0; }
    [[nodiscard]] Lack lack(std::uintmax_t free_clusters) const;
};
// The sizes are those of the new files, each to be known by the caller: a song to convert is estimated until it is made.
[[nodiscard]] PlanRoom room_of(const DriveContents& seen, const DrivePlan& plan, const Deletions& deletions,
                               const std::vector<std::uintmax_t>& new_file_sizes, const Leftovers& leftovers,
                               std::uintmax_t cluster_bytes);

} // namespace tidystick
