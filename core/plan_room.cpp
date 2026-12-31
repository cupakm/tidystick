// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "plan_room.h"

#include <QFile>
#include <QString>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

namespace tidystick {
namespace {

const PlannedEntry& planned(const DrivePlan& plan, int entry) {
    return plan.at(static_cast<std::size_t>(entry));
}

const DriveEntry& listed(const DriveContents& seen, int on_drive) {
    return seen.entries.at(static_cast<std::size_t>(on_drive));
}

// Of the places on the drive, those marked.
class Marks {
public:
    explicit Marks(const DriveContents& seen) : m_marks(seen.entries.size()) {}

    void set(int on_drive) { m_marks.at(static_cast<std::size_t>(on_drive)) = true; }
    [[nodiscard]] bool has(int on_drive) const { return on_drive != no_entry && m_marks.at(static_cast<std::size_t>(on_drive)); }

private:
    std::vector<bool> m_marks;
};

std::uintmax_t clusters_of_files(const DriveContents& seen, const std::vector<int>& on_drive, std::uintmax_t cluster_bytes) {
    std::uintmax_t clusters = 0;
    for (const int entry : on_drive) {
        // A folder's own are few, and not known.
        clusters += listed(seen, entry).folder ? 0 : clusters_of(listed(seen, entry).size, cluster_bytes);
    }
    return clusters;
}

// TIDYSTK.TMP may stay also for want of room for a rescue, which shows only once deletions have run.
bool may_stay(const UnfinishedCopyFate& fate) {
    return fate.stays || !fate.goes_first;
}

// The most slots the plan takes in the top folder at any time.
std::uintmax_t most_slots_in_the_top(const DriveContents& seen, const DrivePlan& plan, const Deletions& deletions,
                                     bool has_new_files, const Leftovers& leftovers) {
    // Beside the entries of the plan: the copy folder while files are copied, and TIDYSTK.TMP where it stays.
    const std::uintmax_t slots_of_the_unfinished = leftovers.unfinished_copy ? slots_of_a_name_of_ours : 0;
    const std::uintmax_t slots_of_ours = (has_new_files ? slots_of_a_name_of_ours : 0) + slots_of_the_unfinished;
    const Names wanted = names_of(plan, top_entry);
    // Every copy goes through the copy folder in the top folder, whatever folder it is for.
    std::uintmax_t most = has_new_files ? slots_in_a_top_folder(wanted, slots_of_ours) : 0;
    if (keeps_its_order(seen, plan, top_entry, leftovers.out_of_order)) {
        return most;
    }
    const bool unfinished_stays = may_stay(fate_of_unfinished_copy(seen, deletions, leftovers));
    most = std::max(most, slots_in_a_top_folder(wanted, unfinished_stays ? slots_of_the_unfinished : 0));
    if (!has_arrivals(seen, plan, top_entry)) {
        return most;
    }
    // Entries come before others have left: for a while there may be all of them, and those of ours.
    Names names;
    for (const int entry : listed(seen, top_entry).children) {
        // Gone before anything arrives.
        if (!std::ranges::contains(deletions.first, entry)) {
            names.push_back(listed(seen, entry).name);
        }
    }
    for (const int entry : planned(plan, top_entry).children) {
        if (!is_in_place(seen, plan, entry)) {
            names.push_back(planned(plan, entry).name);
        }
    }
    return std::max(most, slots_in_a_top_folder(names, slots_of_ours));
}

} // namespace

std::vector<int> hung_entries(const DrivePlan& plan, int from) {
    if (plan.empty()) {
        return {};
    }
    std::vector<int> hung{from};
    // Asked of many files in turn, which need no list as long as the plan.
    if (planned(plan, from).children.empty()) {
        return hung;
    }
    std::vector<bool> found(plan.size());
    found.at(static_cast<std::size_t>(from)) = true;
    for (std::size_t next = 0; next < hung.size(); ++next) {
        for (const int child : planned(plan, hung[next]).children) {
            if (found.at(static_cast<std::size_t>(child))) {
                throw std::logic_error("the plan hangs an entry on itself");
            }
            found.at(static_cast<std::size_t>(child)) = true;
            hung.push_back(child);
        }
    }
    return hung;
}

Place place_in(const DrivePlan& plan, int folder, bool is_folder) {
    Place place{.path = {}, .folder = is_folder};
    for (int at = folder; at != top_entry; at = planned(plan, at).parent) {
        place.path.prepend(QFile::decodeName(planned(plan, at).name.c_str()));
    }
    return place;
}

bool is_in_place(const DriveContents& seen, const DrivePlan& plan, int entry) {
    const PlannedEntry& wanted = planned(plan, entry);
    return wanted.on_drive != no_entry && listed(seen, wanted.on_drive).name == wanted.name &&
           (entry == top_entry || listed(seen, wanted.on_drive).parent == planned(plan, wanted.parent).on_drive);
}

bool has_arrivals(const DriveContents& seen, const DrivePlan& plan, int folder) {
    return std::ranges::any_of(planned(plan, folder).children, [&](int entry) { return !is_in_place(seen, plan, entry); });
}

bool keeps_its_order(const DriveContents& seen, const DrivePlan& plan, int folder, const std::set<int>& out_of_order) {
    const int on_drive = planned(plan, folder).on_drive;
    if (on_drive == no_entry || out_of_order.contains(on_drive) || has_arrivals(seen, plan, folder)) {
        return false;
    }
    std::vector<int> wanted;
    std::ranges::transform(planned(plan, folder).children, std::back_inserter(wanted),
                           [&plan](int entry) { return planned(plan, entry).on_drive; });
    std::vector<int> staying = listed(seen, on_drive).children;
    const std::set<int> stays(wanted.begin(), wanted.end());
    std::erase_if(staying, [&stays](int entry) { return !stays.contains(entry); });
    return wanted == staying;
}

Names names_of(const DrivePlan& plan, int folder) {
    Names names;
    std::ranges::transform(planned(plan, folder).children, std::back_inserter(names),
                           [&plan](int entry) { return planned(plan, entry).name; });
    return names;
}

Deletions sorted_deletions(const DriveContents& seen, const DrivePlan& plan) {
    // By the folder's place on the drive: only what is in one of those can be in the way of a new name.
    std::set<std::pair<int, QString>> new_names;
    // A file of the drive that a converted song replaces goes once that is whole on the drive.
    Marks replaced(seen);
    for (const int folder : hung_entries(plan)) {
        for (const int entry : planned(plan, folder).children) {
            const PlannedEntry& wanted = planned(plan, entry);
            if (wanted.on_drive == no_entry) {
                new_names.emplace(planned(plan, folder).on_drive, name_key(wanted.name));
            }
            if (wanted.replaces != no_entry) {
                replaced.set(planned(plan, wanted.replaces).on_drive);
            }
        }
    }
    Marks goes(seen);
    for (const PlannedEntry& wanted : plan) {
        if (wanted.deleted && wanted.on_drive != no_entry) {
            goes.set(wanted.on_drive);
        }
    }
    // The folders come before what is in them: a name taken by one holds for what is in it.
    Marks late(seen);
    // Folders that go, but not before what is in them has left or was replaced.
    Marks still_needed(seen);
    const auto entries = static_cast<int>(seen.entries.size());
    for (int entry = top_entry; entry < entries; ++entry) {
        const int parent = listed(seen, entry).parent;
        if (!goes.has(entry) || replaced.has(entry)) {
            for (int up = parent; goes.has(up); up = listed(seen, up).parent) {
                still_needed.set(up);
            }
        }
        if (goes.has(entry) && (replaced.has(entry) ||
                                (goes.has(parent) ? late.has(parent)
                                                  : new_names.contains({parent, name_key(listed(seen, entry).name)})))) {
            late.set(entry);
        }
    }
    Deletions deletions;
    for (int entry = entries - 1; entry >= top_entry; --entry) {
        if (goes.has(entry)) {
            (late.has(entry) || still_needed.has(entry) ? deletions.after : deletions.first).push_back(entry);
        }
    }
    return deletions;
}

UnfinishedCopyFate fate_of_unfinished_copy(const DriveContents& seen, const Deletions& deletions, const Leftovers& leftovers) {
    if (!leftovers.unfinished_copy) {
        return {};
    }
    const UnfinishedCopy& copy = *leftovers.unfinished_copy;
    UnfinishedCopyFate fate{.stays = !copy.compared || copy.stays || std::ranges::any_of(copy.unreadable, [&deletions](int on_drive) {
        return !std::ranges::contains(deletions.first, on_drive) && !std::ranges::contains(deletions.after, on_drive);
    })};
    // Those that nothing takes the place of go together with TIDYSTK.TMP.
    std::ranges::copy_if(copy.sharers, std::back_inserter(fate.to_rescue),
                         [&deletions](int on_drive) { return !std::ranges::contains(deletions.first, on_drive); });
    fate.goes_first = fate.to_rescue.empty() && std::ranges::none_of(copy.sharers, [&](int on_drive) {
        return leftovers.with_work_folder.contains(listed(seen, on_drive).parent);
    });
    return fate;
}

Leftovers once_rescued(const DriveContents& seen, Leftovers leftovers) {
    if (leftovers.unfinished_copy) {
        for (const int on_drive : leftovers.unfinished_copy->sharers) {
            leftovers.out_of_order.insert(listed(seen, on_drive).parent);
        }
    }
    return leftovers;
}

bool goes_before_the_rescued(const DriveContents& seen, const Leftovers& leftovers, int on_drive) {
    return !listed(seen, on_drive).folder && !leftovers.rescued.contains(on_drive) &&
           !leftovers.with_work_folder.contains(listed(seen, on_drive).parent);
}

Lack PlanRoom::lack(std::uintmax_t free_clusters) const {
    if (lacks_slots) {
        return Lack::slots_in_the_top;
    }
    if (free_clusters + made_for_the_rescued < with_those_not_found(for_the_rescued)) {
        return Lack::for_the_rescued;
    }
    if (free_clusters + made_first() < needed()) {
        return has_new_files ? Lack::for_the_files : Lack::for_the_order;
    }
    return Lack::none;
}

PlanRoom room_of(const DriveContents& seen, const DrivePlan& plan, const Deletions& deletions,
                 const std::vector<std::uintmax_t>& new_file_sizes, const Leftovers& leftovers, std::uintmax_t cluster_bytes) {
    const auto clusters_of_sizes = [cluster_bytes](const std::vector<std::uintmax_t>& sizes) {
        std::uintmax_t clusters = 0;
        for (const std::uintmax_t size : sizes) {
            clusters += clusters_of(size, cluster_bytes);
        }
        return clusters;
    };
    PlanRoom room{.has_new_files = !new_file_sizes.empty(),
                  .new_files = clusters_of_sizes(new_file_sizes),
                  .left_behind = clusters_of_sizes(leftovers.file_sizes),
                  .deleted_first = clusters_of_files(seen, deletions.first, cluster_bytes),
                  .deleted_after = clusters_of_files(seen, deletions.after, cluster_bytes),
                  .not_found = seen.clusters_not_found};
    if (leftovers.unfinished_copy) {
        const UnfinishedCopy& copy = *leftovers.unfinished_copy;
        // On the clusters of a file it makes no room: they are those of the file.
        const bool makes_room = copy.sharers.empty() && !fate_of_unfinished_copy(seen, deletions, leftovers).stays;
        room.left_behind += makes_room ? clusters_of(copy.size, cluster_bytes) : 0;
    }
    if (!leftovers.rescued.empty()) {
        room.made_for_the_rescued = room.left_behind;
        for (const int on_drive : deletions.first) {
            // On clusters of TIDYSTK.TMP it makes no room to count on.
            const bool shares = leftovers.unfinished_copy && std::ranges::contains(leftovers.unfinished_copy->sharers, on_drive);
            const bool makes_room = !shares && goes_before_the_rescued(seen, leftovers, on_drive);
            room.made_for_the_rescued += makes_room ? clusters_of(listed(seen, on_drive).size, cluster_bytes) : 0;
        }
        for (const auto& [on_drive, old_size] : leftovers.rescued) {
            room.for_the_rescued = std::max(room.for_the_rescued,
                                            clusters_of(listed(seen, on_drive).size, cluster_bytes) + clusters_of_the_copy_folder);
            // Beside TIDYSTK.TMP an old one makes no room of its own.
            room.made_for_the_rescued += leftovers.unfinished_copy ? 0 : clusters_of(old_size, cluster_bytes);
        }
    }
    room.lacks_slots = seen.top_slots && most_slots_in_the_top(seen, plan, deletions, room.has_new_files, leftovers) > *seen.top_slots;
    std::uintmax_t for_one_order = 0;
    for (const int folder : hung_entries(plan)) {
        if (!planned(plan, folder).folder || keeps_its_order(seen, plan, folder, leftovers.out_of_order)) {
            continue;
        }
        const Names names = names_of(plan, folder);
        const std::uintmax_t clusters = clusters_to_order(names, cluster_bytes);
        for_one_order = std::max(for_one_order, clusters);
        const bool is_new = planned(plan, folder).on_drive == no_entry;
        room.new_folders += is_new ? clusters_of_folder(names, cluster_bytes) : 0;
        room.beside_the_files += is_new || has_arrivals(seen, plan, folder) ? clusters : 0;
    }
    room.beside_the_files += for_one_order + (room.has_new_files ? clusters_of_the_copy_folder : 0);
    return room;
}

} // namespace tidystick
