// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The order of a directory on a FAT or exFAT drive, set by renames alone (docs/design/core-write.md says how). Every
// function here throws: Refusal, or the file system's own errors.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/types.h>

namespace tidystick {

using Names = std::vector<std::string>;

// Upper case 8.3 names take one directory slot each, so no hole is left before them (docs/design/core-write.md).
inline constexpr const char* first_work_folder = "TIDYSTK1";
inline constexpr const char* second_work_folder = "TIDYSTK2";
// In the drive's top folder: the folder a file is copied in, and those for files whose clusters are not theirs alone
// (copy_folders.h).
inline constexpr const char* copy_folder = "TIDYSTK3";
inline constexpr std::array rescue_folders{"TIDYSTK4", "TIDYSTK5"};
// In the copy folder: the file being copied; it gets its name once it is whole. 1.2.4 and before had it in the top folder.
inline constexpr const char* unfinished_copy = "TIDYSTK.TMP";
// An empty file in each of those folders, first in it.
inline constexpr const char* folder_mark = "TIDYSTK.DAT";

// The most a name takes in a directory: FAT 32 bytes per 13 characters and one more, exFAT 32 per 15 and two more.
inline constexpr std::uintmax_t fewest_characters_a_slot = 13;
// In a top folder beside its files: the two work folders and the volume label, at least a slot each.
inline constexpr std::uintmax_t slots_of_the_rest = 3;
// The slots the copy folder takes in a top folder, or TIDYSTK.TMP where it stays: one 8.3 name, one slot.
inline constexpr std::uintmax_t slots_of_a_name_of_ours = 1;

// The names in the order the directory holds them.
[[nodiscard]] Names names_in(const std::filesystem::path& folder);

// The same without what an interrupted copying left in a top folder, which stays where it is.
[[nodiscard]] Names names_to_order(const std::filesystem::path& folder);

// Whether a name on the drive is `own`, one of ours. Case is ignored in ASCII letters alone: a name with another script's
// letter that folds to one of them (a dotless ı for an i) is the user's.
[[nodiscard]] bool is_own_name(std::string_view name, std::string_view own);

// A folder that fills a hole while the order is set.
[[nodiscard]] bool is_plug(std::string_view name);

[[nodiscard]] bool has_work_folder(const std::filesystem::path& folder);

[[nodiscard]] dev_t device_of(const std::filesystem::path& path);

// The top folder of the drive the path is on.
[[nodiscard]] std::filesystem::path drive_root(std::filesystem::path path);

[[nodiscard]] bool is_fat(const std::filesystem::path& folder);
[[nodiscard]] bool is_exfat(const std::filesystem::path& folder);

// The most clusters of a drive that count as free and that the system may answer "no space" for all the same: with one more
// free it finds one, wherever it looks from. More than none on exFAT alone.
[[nodiscard]] std::uintmax_t clusters_not_found(const std::filesystem::path& folder);

// A rename that never replaces an existing file.
void move_entry(const std::filesystem::path& from, const std::filesystem::path& to);

// Makes `folder/name` a folder, refusing a file of that name: every rename of the order would fail as a change.
void make_work_folder(const std::filesystem::path& folder, std::string_view name);

// The path from the drive's top folder, for a message; empty for the top folder itself.
[[nodiscard]] std::string path_from_top(const std::filesystem::path& top, const std::filesystem::path& path);

// What becomes of an interrupted run's entry whose name is taken meanwhile: it stays and is reported once the others are
// back, or it comes back under the next free name.
enum class TakenName { refuse, rename };

// Empties and removes the work folders of an interrupted run, and its plugs, not the user's folders of such a name.
void bring_back(const std::filesystem::path& folder, const Names& users, TakenName taken_name = TakenName::refuse);

// What bring_back() makes of a folder by TakenName::rename: per entry its name then and where it is now.
[[nodiscard]] std::vector<std::pair<std::string, std::filesystem::path>> entries_brought_back(
    const std::filesystem::path& folder);

[[nodiscard]] std::uintmax_t clusters_of(std::uintmax_t bytes, std::uintmax_t cluster_bytes);

// The clusters that a folder of these names takes at most, and that setting their order does.
[[nodiscard]] std::uintmax_t clusters_of_folder(const Names& names, std::uintmax_t cluster_bytes);
[[nodiscard]] std::uintmax_t clusters_to_order(const Names& names, std::uintmax_t cluster_bytes);

// The slots of a top folder of fixed size (FAT16); none where the folder grows.
[[nodiscard]] std::optional<std::uintmax_t> fixed_slots_of(const std::filesystem::path& folder);

// The slots that names take at most in such a folder; extra_slots counts slots the run itself will add.
[[nodiscard]] std::uintmax_t slots_in_a_top_folder(const Names& names, std::uintmax_t extra_slots = 0);

// Refuses names that do not fit it.
void check_fixed_slots(const std::filesystem::path& folder, const Names& names, std::uintmax_t extra_slots = 0);

// Sets the order, or puts the entries back before it fails; what would run out of space halfway is refused before the
// first rename, and the plug pass, which a first pass may leave needed, before it starts.
void set_order(const std::filesystem::path& folder, const Names& wanted);

} // namespace tidystick
