// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_conversion.h"
#include "audio_tags.h"
#include "drive_contents.h"
#include "drive_names.h"
#include "incoming.h"
#include "plan_room.h"
#include "write_drive.h"

#include <QString>
#include <QStringList>

#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace tidystick {

// What differs from the drive; `inside` for a folder in which something differs, `converted` for a song of the drive
// that is converted to another format (a new one that is converted is `added`).
enum class Mark { none, added, moved, renamed, moved_renamed, deleted, inside, converted };

// Why a name cannot be given to an entry.
enum class NameProblem {
    none,
    empty,
    character,  // one that FAT forbids
    end,        // a dot or a space at its end
    too_long,
    reserved,   // Tidystick's own, a trash's, or one that makes a file start a computer
    taken,      // another entry of the folder has it, or one that differs from it only in case
    boot_file,  // the entry or a file in it would start a computer by it
};

enum class SortKey { name, track, date };

enum class DuplicatePolicy { leave_out, keep_both };

// For players that sort by name: a number and a space before each name, in the order of the list.
enum class Numbering { add, remove };

// The list of a drive's entries as the user wants it, beside what is on the drive. Nothing here touches the drive.
// An entry keeps its number while the list lives; one that was taken out again hangs on no folder. One that is to be
// deleted from the drive stays in its folder, marked, with all that is in it, until the write; the plan for the write
// (write_plan) hangs it on no folder. An entry that is on the drive has the number it has in seen(): its place in the
// plan is its index there.
class Arrangement {
public:
    // The children of some folders, before and after; every change of the list is one, so it can be taken back.
    struct FolderChange {
        int folder = no_entry;
        std::vector<int> before;
        std::vector<int> after;
    };
    // What an entry's name and mark become.
    struct EntryChange {
        int entry = no_entry;
        std::string name_before;
        std::string name_after;
        bool deleted_before = false;
        bool deleted_after = false;
        // Whether the name carries a number that Tidystick put there; a name typed by the user never does.
        bool numbered_before = false;
        bool numbered_after = false;
        // The format the song is converted to on its way.
        std::optional<AudioFormat> converted_before;
        std::optional<AudioFormat> converted_after;
    };
    struct Change {
        std::vector<FolderChange> folders;
        std::vector<EntryChange> entries;

        [[nodiscard]] bool empty() const { return folders.empty() && entries.empty(); }
    };

    // What numbering changes, and the names it left as they are, with why.
    struct Numbered {
        Change change;
        std::vector<std::pair<QString, NameProblem>> refused;
    };

    // What a conversion changes, and what it leaves out: chosen files that are no songs, songs in that format already,
    // and the names the new ending cannot be given to (the same as another, too long, not allowed).
    struct Converted {
        Change change;
        int not_audio = 0;
        int same_format = 0;
        QStringList refused;
    };

    // What a move would do, and the names it cannot take along: as the other folder has such a name already or cannot
    // hold it, and as they, or a file in them, would make the drive start a computer.
    struct Move {
        Change change;
        QStringList name_taken;
        QStringList boot_files;
    };

    Arrangement() = default;
    explicit Arrangement(DriveContents contents);

    [[nodiscard]] const DriveContents& seen() const { return m_seen; }
    [[nodiscard]] const DrivePlan& plan() const { return m_plan; }
    [[nodiscard]] const PlannedEntry& entry(int number) const {
        const PlannedEntry& planned = m_plan.at(static_cast<std::size_t>(number));
        // An entry that is on the drive has its index in seen() for its number.
        assert(planned.on_drive == no_entry || planned.on_drive == number);
        return planned;
    }
    [[nodiscard]] const std::vector<int>& children(int folder) const { return entry(folder).children; }
    [[nodiscard]] QString name(int number) const;
    // The name it had on the computer, when the drive cannot hold that one; else empty.
    [[nodiscard]] QString name_before(int number) const { return details(number).name_before; }
    [[nodiscard]] std::int64_t modified(int number) const { return details(number).modified; }
    [[nodiscard]] bool is_audio(int number) const { return details(number).audio; }
    [[nodiscard]] Mark mark(int number) const { return details(number).mark; }
    // To be deleted from the drive: itself, or the folder it is in.
    [[nodiscard]] bool is_deleted(int number) const { return entry(number).deleted; }
    [[nodiscard]] const std::optional<AudioTags>& tags(int number) const;
    // The format the song is converted to on its way, if it is. A mark for the format that its contents, read later, turn out
    // to have is none; it stays in the entry, as undo and redo set it.
    [[nodiscard]] std::optional<AudioFormat> conversion(int number) const;
    // The format the song is in: as its contents tell, else by the ending of its name on the drive or the computer.
    [[nodiscard]] AudioFormat source_format(int number) const;
    // It is converted from a lossy format to another, which loses a little more.
    [[nodiscard]] bool loses_more(int number) const;
    // The marks follow by update_marks(), when the song's conversion counts no more.
    void set_tags(int number, const std::optional<AudioTags>& tags);
    // Where the file can be read now; `root` is the drive's top folder.
    [[nodiscard]] std::filesystem::path readable_path(int number, const std::filesystem::path& root) const;

    // A file manager's folder of deleted files; what is in it is not shown, and stays as it is unless it is emptied.
    [[nodiscard]] bool is_trash(int number) const;
    // Of what is not to be deleted.
    [[nodiscard]] std::uintmax_t bytes_in(int number) const { return bytes_under(number, false, {}); }
    // A file's size, a folder's of what is in it, as the write leaves them, a converted song at the size it is likely
    // to have by the settings (likely_size); for an entry to be deleted, what it takes on the drive now.
    [[nodiscard]] std::uintmax_t listed_size(int number, const ConversionSettings& settings = {}) const {
        return bytes_under(number, is_deleted(number), settings);
    }
    // The inner entry is the outer one or somewhere under it.
    [[nodiscard]] bool is_within(int inner, int outer) const;
    // Shown entries that hang on the top folder, folders before what is in them.
    [[nodiscard]] std::vector<int> shown_entries() const;
    [[nodiscard]] bool has_audio() const;
    // Such a folder is in the drive's top folder, wherever it is wanted.
    [[nodiscard]] bool was_top_folder(const QString& name) const;
    // Another drive is mounted on the folder itself: nothing comes into it, and it is never moved, renamed or deleted.
    [[nodiscard]] bool is_other_drive(int number) const;
    // A folder that something may be put into, by a move or from the computer: not the trash, where nothing shows it, nor
    // one that is to be deleted or that another drive is mounted on.
    [[nodiscard]] bool takes_entries(int number) const;
    // The top folder, the trash and what is to be deleted stay as they are.
    [[nodiscard]] bool can_move_or_rename(int number) const;
    // A folder whose entries may be sorted and numbered; one with another drive on it is listed empty.
    [[nodiscard]] bool can_sort(int number) const;
    // None of the entries is on the drive, nor anything in them: they are taken out of the list, with nothing to be deleted.
    [[nodiscard]] bool are_new(const std::vector<int>& entries) const;

    [[nodiscard]] bool differs_from_drive() const;
    // What the drive is to be told: the entries to delete hang on no folder; a song of the drive that is converted is
    // a new entry in its place, made by the settings given, which replaces it, marked deleted.
    [[nodiscard]] DrivePlan write_plan(const ConversionSettings& settings = {}) const;
    // The songs that are converted on their way, by the format they go to.
    [[nodiscard]] std::map<AudioFormat, int> conversions() const;
    // Those marked for a format they turned out to have, by that format: the marks that count as none.
    [[nodiscard]] std::map<AudioFormat, int> converted_already() const;
    [[nodiscard]] bool has_lossy_conversions() const;
    // The songs of the drive whose converted copies replace them: the originals that go.
    [[nodiscard]] std::vector<int> replaced_by_conversions() const;
    // What the write will count of the plan, but a converted song at the size it is likely to have by the settings
    // (likely_size).
    [[nodiscard]] PlanRoom room(const ConversionSettings& settings, const Leftovers& leftovers,
                                std::uintmax_t cluster_bytes) const;
    // The entries of the drive that are to be deleted and are not in a folder that is: what is to be asked about.
    [[nodiscard]] std::vector<int> deletions() const;
    // How much of the drive goes, with all that is in those.
    struct DeletedCounts {
        int files = 0;
        int folders = 0;
    };
    [[nodiscard]] DeletedCounts deleted_counts() const;
    [[nodiscard]] bool has_deletions() const;
    // Where an entry of the drive is now, as the drive has it: a folder ends with a slash.
    [[nodiscard]] QString path_on_drive(int number) const;
    // Folders of the trash that hold something that is not deleted yet.
    [[nodiscard]] bool has_trash_to_empty() const;
    [[nodiscard]] std::uintmax_t trash_bytes() const;

    // Changes; none is made before apply().
    [[nodiscard]] Move move(const std::vector<int>& entries, int folder, int row) const;
    [[nodiscard]] Change sort(int folder, SortKey key) const;
    // What is new and holds nothing from the drive is taken out of the list; the rest is marked for deletion, with all
    // that is in it. The trash is emptied, not deleted. What holds a folder with another drive mounted on it stays.
    [[nodiscard]] Change delete_entries(const std::vector<int>& entries) const;
    [[nodiscard]] Change empty_trash() const;
    // The names of the folder's entries, and of those in the folders under it, with their numbers put before them (in
    // the order of the list, trash and deletions left out) or taken off. Only a number of ours goes: one put by this
    // list, or one of a folder that a number run was read from (most names, one width that number() writes for a
    // count near the folder's, no number twice, none far beyond the count), so that a song's own number
    // ("99 Luftballons") or a year ("1987 First") stays. A name that could not be used with the change is left as it
    // is.
    [[nodiscard]] Numbered number(int folder, Numbering how) const;
    // Whether the entry can have the name, and the change that gives it; empty when it cannot, or has it.
    [[nodiscard]] NameProblem name_problem(int number, const QString& name) const;
    [[nodiscard]] Change rename(int number, const QString& name) const;
    // Whether the entries, or the folders among them, hold a song that could be converted.
    [[nodiscard]] bool has_songs(const std::vector<int>& entries) const;
    // Marks the songs among the entries, and in the folders among them, to be converted to the format on their way:
    // each gets the format's ending. A song in that format is left as it is, or, when it is marked for another one,
    // is no longer converted.
    [[nodiscard]] Converted convert(const std::vector<int>& entries, AudioFormat target) const;
    // How many of the files have the name of one that is there already: those that add() leaves out by that policy.
    [[nodiscard]] int count_duplicates(const Incoming& incoming, int folder) const;
    // Adds the entries to the list's numbers, hanging on no folder until the change is applied.
    [[nodiscard]] Change add(const Incoming& incoming, int folder, int row, DuplicatePolicy policy);

    // Sets a folder's children; the marks follow by update_marks().
    void set_children(int folder, std::vector<int> list);
    void set_entry(int number, const std::string& name, bool deleted, bool numbered = false,
                   std::optional<AudioFormat> converted = std::nullopt);
    void apply(const Change& change);
    void take_back(const Change& change);
    void update_marks();

    // The same wishes for a drive that is no longer as it was read: what is gone is dropped, what is new stands behind
    // the others, and a file added here that is on the drive meanwhile is the one there. Should the wishes not all carry
    // over (folders that would stand in each other, as the place of one is gone), the list as it is on the drive, and
    // `carried_over` is set to false. `dropped` gets the names of the new entries whose folder is gone.
    [[nodiscard]] Arrangement rebased(const DriveContents& fresh, bool* carried_over = nullptr,
                                      QStringList* dropped = nullptr) const;

private:
    struct Details {
        std::uintmax_t size = 0;
        std::int64_t modified = 0;
        bool audio = false;
        QString name_before;
        std::optional<AudioTags> tags;
        Mark mark = Mark::none;
    };

    class Rebase;

    [[nodiscard]] const Details& details(int number) const { return m_details.at(static_cast<std::size_t>(number)); }
    [[nodiscard]] PlannedEntry& changeable(int number) { return m_plan.at(static_cast<std::size_t>(number)); }
    [[nodiscard]] Details& details(int number) { return m_details.at(static_cast<std::size_t>(number)); }
    [[nodiscard]] const DriveEntry& seen_entry(int on_drive) const {
        return m_seen.entries.at(static_cast<std::size_t>(on_drive));
    }
    // Those under it, it among them, every folder before what is in it.
    [[nodiscard]] std::vector<int> entries_under(int number) const { return hung_entries(m_plan, number); }
    [[nodiscard]] bool has_ancestor_in(int number, const std::set<int>& entries) const;
    // Of what is not to be deleted, or with `on_drive_now` of what is on the drive now.
    [[nodiscard]] std::uintmax_t bytes_under(int number, bool on_drive_now, const ConversionSettings& settings) const;
    // As the write leaves it: a converted song's is estimated.
    [[nodiscard]] std::uintmax_t size_to_come(int number, const ConversionSettings& settings) const;
    [[nodiscard]] bool holds_entry_of_drive(int number) const;
    // It, or a folder in it, has another drive mounted on it, which keeps it from being deleted.
    [[nodiscard]] bool holds_other_drive(int number) const;
    [[nodiscard]] bool is_below_deleted_of_drive(int number) const;
    // The entry's change that leaves everything as it is, for a change of one part of it.
    [[nodiscard]] EntryChange unchanged(int number) const;
    // The name it has on the drive, or had on the computer.
    [[nodiscard]] QString original_name(int number) const;
    // A conversion to the format would make what the song is already: by its contents, else by the ending of its name.
    [[nodiscard]] bool is_in_format(int number, AudioFormat target) const;
    // The files under the entries that a conversion may take: no folder, nothing deleted, nothing in the trash.
    [[nodiscard]] std::vector<int> files_in(const std::vector<int>& entries) const;
    // The folder's entries by what the drive compares of their names.
    [[nodiscard]] std::map<QString, int> by_key(int folder) const;
    // Of the maps by folder the folder's, made by by_key() when it is asked for first.
    std::map<QString, int>& known_names(std::map<int, std::map<QString, int>>& known, int folder) const;
    // What stands against the name for the entry in the folder, where it is or is to come. `is_taken` answers for the name
    // by its name_key(): each change knows the names as it leaves them.
    [[nodiscard]] NameProblem name_problem_in(int number, int folder, const QString& name,
                                              const std::function<bool(const QString&)>& is_taken) const;
    // An entry's name before and after numbering.
    struct NumberWish {
        int entry = no_entry;
        std::string before;
        std::string after;
    };
    [[nodiscard]] std::vector<NumberWish> number_wishes(int folder, Numbering how) const;
    // Of a folder's entries those with a number before the name that Tidystick put there.
    [[nodiscard]] std::set<int> own_numbers(const std::vector<int>& listed) const;
    // Whether the entry, or what is in it, would be a boot file in the folder; as_name gives the entry itself another
    // name, else its own stands.
    [[nodiscard]] bool makes_boot_file(int number, int folder, const QString& as_name = {}) const;
    int add_entry(const IncomingEntry& incoming, const QString& name, int parent);
    // The change that add() answers with, and how many files it left out.
    struct Added {
        Change change;
        int left_out = 0;
    };
    Added add_all(const Incoming& incoming, int folder, int row, DuplicatePolicy policy);
    void sort_children(std::vector<int>& list, SortKey key) const;
    void mark_children(int folder);
    // Entries that hang on the top folder, the trash's too.
    [[nodiscard]] std::vector<int> all_entries() const;

    DriveContents m_seen;
    DrivePlan m_plan;
    std::vector<Details> m_details;
    // Entries whose names carry a number put there by number().
    std::set<int> m_numbered;
    // Songs of the drive that rebased() marked for deletion, each with the converted copy on the drive it goes for.
    std::map<int, int> m_replaced;
};

} // namespace tidystick
