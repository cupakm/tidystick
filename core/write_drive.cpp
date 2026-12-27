// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "write_drive.h"

#include "boot_files.h"
#include "copy_folders.h"
#include "drive_lock.h"
#include "drive_names.h"
#include "leftover_copy.h"
#include "open_file.h"
#include "pull_safe.h"
#include "set_order.h"

#include <QFile>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t copy_chunk_bytes = std::size_t{1} << 20U;
// How much may wait in memory: the progress then follows the drive, and a stop takes effect soon.
constexpr std::uintmax_t most_bytes_in_memory = std::uintmax_t{8} << 20U;
// FAT's file size has 32 bits.
constexpr std::uintmax_t largest_fat_file = 0xffffffffU;
// The lowest bit rate of music and speech, 6 kbit/s (Opus: RFC 6716, 1): only near silence takes less.
constexpr std::uintmax_t least_song_bytes_a_second = 750;
// The names a song left out of its conversion tries for its own: "a.flac", then "a (2).flac" up to this.
constexpr int most_name_copies = 99;
// The copy folder holds two names.
constexpr std::uintmax_t clusters_of_the_copy_folder = 1;
// What a rescued file takes beside its content: a folder of its own in the rescue folder, and a longer one it comes back to.
constexpr std::uintmax_t folder_clusters_of_a_rescued_file = 2;
// The rescue folder itself, and a plug's.
constexpr std::uintmax_t clusters_of_the_rescue_folders = 2;
// What a rescued file is full of at first begins a cluster, whatever its size: 512 bytes at least.
constexpr std::size_t trial_bytes = 512;

class Writer {
public:
    Writer(fs::path root, const DriveContents& seen, DrivePlan plan,
           const std::function<void(const WriteProgress&)>& report, const std::stop_token& stop)
        : m_root(std::move(root)), m_seen(seen), m_plan(std::move(plan)), m_report(report), m_stop(stop), m_copies(m_root) {}

    // Nothing on the drive changes before this has passed.
    void check() {
        report(WritePhase::checking);
        if (read_contents(m_root, m_stop) != m_seen) {
            throw Refusal({ErrorKind::changed});
        }
        convert_songs();
        // Converting can take long: the drive is compared once more, so that nothing moves on a reading that is old.
        if (m_conversions && read_contents(m_root, m_stop) != m_seen) {
            throw Refusal({ErrorKind::changed});
        }
        for (const int entry : seen(top_entry).children) {
            m_listed_in_top.push_back(seen(entry).name);
        }
        list_wanted();
        find_sharers();
        check_other_drives();
        sort_out_deletions();
        // The boot files first, so that a name that would make one is refused as that, not as a name the drive
        // cannot hold.
        check_boot_files();
        check_names();
        check_sources();
        check_space();
    }

    // The counts of what check() did already.
    WriteCounts write() {
        report(WritePhase::moving);
        remove_worthless_copies(m_root, m_listed_in_top);
        if (m_leftover && !m_leftover_stays && leftover_goes_first()) {
            // Nothing that is kept is on its clusters, but for old files that a rescue folder holds. Nothing is written until
            // it is gone.
            const LeftoverCopy& leftover = *m_leftover;
            remove_old_ones_of_the_rescued();
            delete_entries(taken_from_first_deletions([this](int on_drive) { return std::ranges::contains(m_sharers, on_drive); }));
            remove_leftover(leftover);
        }
        if (!m_rescued.empty()) {
            // What of the deletions makes room for the rescued files.
            delete_entries(taken_from_first_deletions([this](int on_drive) { return goes_before_the_rescued(on_drive); }));
        }
        finish_the_rescue();
        // As they are on the drive, not as they are wanted: a folder before what comes back in it.
        for (std::size_t entry = 0; entry < m_seen.entries.size(); ++entry) {
            const fs::path path = path_of_seen(static_cast<int>(entry));
            if (m_seen.entries[entry].folder && device_of(path) == m_seen.device) {
                bring_back(path, {}, TakenName::rename);
            }
        }
        m_work_folders_are_empty = true;
        if (m_leftover && !m_leftover_stays) {
            LeftoverCopy& leftover = *m_leftover;
            // What of the deletions makes room for the rescue.
            delete_entries(taken_from_first_deletions([this](int on_drive) { return goes_before_the_rescue(on_drive); }));
            rescue_sharers(leftover);
        }
        // What nothing that is copied or moved comes to replace.
        delete_entries(m_delete_first);
        arrange();
        // Running out of space while the files are copied is about the files, wherever the call that found it was.
        try {
            copy_files();
            remove_copy_folder();
            if (!m_delete_after.empty()) {
                // A file is deleted for its replacement only once that is on the drive, not in the system's memory.
                write_back();
            }
        } catch (const std::system_error& error) {
            if (error.code() != std::errc::no_space_on_device) {
                throw;
            }
            throw Refusal({ErrorKind::no_space_for_files});
        }
        m_deleting_late = true;
        delete_entries(m_delete_after);
        bring_parked_back();
        order_folders();
        read_back();
        return m_counts;
    }

    // After a failure: as much as can be put where it belongs.
    void tidy_up() noexcept {
        try {
            // A rescue folder that is whole stays for the next run.
            remove_worthless_copies(m_root, m_listed_in_top);
            // Once an old file may be gone its copy is all there is.
            if (!m_deleting_late) {
                remove_parked_copies();
            }
            // What of the drive waits in a work folder goes back where it was seen, under its seen name, not
            // under a second one when its wanted name is still taken.
            restore_parked_seen();
            bring_parked_back_after_a_failure();
        } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): the failure before it is the one to report
        }
    }

private:
    // Where an entry is right now.
    struct Location {
        bool exists = false;
        int parent = no_entry;
        std::string name;
        // In its parent's first work folder, as its name was taken when it came.
        bool parked = false;
    };

    struct SongToConvert {
        int entry = no_entry;
        int parent = no_entry;
        fs::path source;
        std::uintmax_t bytes = 0;
        Conversion conversion;
    };

    [[nodiscard]] const PlannedEntry& planned(int entry) const { return m_plan.at(static_cast<std::size_t>(entry)); }
    [[nodiscard]] PlannedEntry& changeable(int entry) { return m_plan.at(static_cast<std::size_t>(entry)); }
    [[nodiscard]] const DriveEntry& seen(int entry) const { return m_seen.entries.at(static_cast<std::size_t>(entry)); }
    [[nodiscard]] Location& location(int entry) { return m_locations.at(static_cast<std::size_t>(entry)); }

    void report(WritePhase phase, std::string name = {}) const {
        m_report({phase, m_bytes_done, m_bytes_total, std::move(name)});
    }

    void stop_if_asked() const {
        if (m_stop.stop_requested()) {
            throw Refusal({ErrorKind::cancelled});
        }
    }

    // Every song to convert is made whole in a folder of the computer before anything on the drive changes, so that the
    // checks below see the sizes of what is copied. One that ffmpeg cannot convert is left out: a new one is not
    // written, one of the drive stays where the converted one was to stand, under its name with its own ending.
    void convert_songs() {
        std::vector<SongToConvert> songs;
        std::vector<int> copied_as_they_are;
        std::set<int> visited;
        std::set<int> replaced;
        std::vector<std::pair<int, int>> waiting{{top_entry, no_entry}};
        while (!waiting.empty()) {
            const auto [entry, parent] = waiting.back();
            waiting.pop_back();
            if (!visited.insert(entry).second) {
                throw std::logic_error("the plan hangs an entry on itself");
            }
            const PlannedEntry& wanted = planned(entry);
            for (const int child : std::views::reverse(wanted.children)) {
                waiting.emplace_back(child, entry);
            }
            if (!wanted.conversion) {
                if (!wanted.folder && wanted.on_drive == no_entry) {
                    copied_as_they_are.push_back(entry);
                }
                continue;
            }
            if (wanted.folder || wanted.on_drive != no_entry) {
                throw std::logic_error("the plan converts what is no new file");
            }
            fs::path source = wanted.source;
            if (wanted.replaces != no_entry) {
                const PlannedEntry& original = planned(wanted.replaces);
                if (original.on_drive == no_entry || original.folder || !original.deleted ||
                    !replaced.insert(wanted.replaces).second) {
                    throw std::logic_error("the plan converts a file of the drive that it does not replace");
                }
                // What an interrupted run left in a work folder is still there: the drive changes only in write().
                source = m_root / readable_path_of(m_seen, original.on_drive);
            }
            std::error_code unknown;
            const std::uintmax_t bytes = fs::file_size(source, unknown);
            songs.push_back({.entry = entry,
                             .parent = parent,
                             .source = std::move(source),
                             .bytes = unknown ? 0 : bytes,
                             .conversion = *wanted.conversion});
            m_bytes_total += songs.back().bytes;
        }
        if (songs.empty()) {
            return;
        }
        // A file that is gone is told before the long part, not after it.
        for (const int entry : copied_as_they_are) {
            check_readable(planned(entry).source, planned(entry).name);
        }
        for (const SongToConvert& song : songs) {
            check_new_song(song);
        }
        const ConversionFolder& folder = m_conversions.emplace();
        check_computer_space(songs, folder);
        for (std::size_t at = 0; at < songs.size(); ++at) {
            const SongToConvert& song = songs[at];
            stop_if_asked();
            report(WritePhase::converting, song.source.filename().string());
            const fs::path output =
                folder.path() / (std::to_string(at) + QFile::encodeName(conversion_ending(song.conversion.target)).toStdString());
            const Converted result = convert_song(song.source, song.conversion, output, m_stop);
            switch (result) {
            case Converted::done:
                changeable(song.entry).source = output;
                ++m_counts.songs_converted;
                break;
            case Converted::failed:
                // It may have gone meanwhile.
                check_new_song(song);
                m_counts.not_converted.push_back(leave_out(song.entry, song.parent, song.source.filename().string()));
                break;
            case Converted::stopped:
                throw Refusal({ErrorKind::cancelled});
            case Converted::computer_full:
            case Converted::computer_folder:
                throw Refusal(error_of_the_computer(result));
            }
            m_bytes_done += song.bytes;
        }
        // The copies count anew.
        m_bytes_done = 0;
        m_bytes_total = 0;
    }

    static struct stat check_readable(const fs::path& source, const std::string& name) {
        struct stat status{};
        if (stat(source.c_str(), &status) != 0 || !S_ISREG(status.st_mode) || access(source.c_str(), R_OK) != 0) {
            throw Refusal({ErrorKind::source_unreadable, name});
        }
        return status;
    }

    // One of the drive was seen there; what cannot be read of it stays as it is.
    void check_new_song(const SongToConvert& song) const {
        if (planned(song.entry).replaces == no_entry) {
            check_readable(song.source, song.source.filename().string());
        }
    }

    // All converted songs wait there at once. Their sizes are estimates: a disk that runs full all the same ends the write
    // when it does. They go by the length a song states, which can be far too long: a song's size bounds it, and before the
    // write is refused the frames of the MP3s are counted.
    void check_computer_space(const std::vector<SongToConvert>& songs, const ConversionFolder& folder) const {
        const std::optional<std::uintmax_t> room = folder.free_bytes();
        if (!room) {
            return;
        }
        const auto needed = [&](bool by_frames) {
            std::uintmax_t bytes = 0;
            for (const SongToConvert& song : songs) {
                stop_if_asked();
                AudioTags about = read_audio_tags(song.source).value_or(AudioTags{});
                if (about.length) {
                    const std::chrono::seconds longest(song.bytes / least_song_bytes_a_second + 1);
                    about.length = std::min(*about.length, longest);
                    if (const auto counted = by_frames ? read_sound_length(song.source, m_stop) : std::nullopt) {
                        about.length = std::min(*about.length, std::chrono::ceil<std::chrono::seconds>(*counted));
                    }
                    stop_if_asked();
                }
                bytes += estimated_size(song.conversion, about, song.bytes);
            }
            return bytes;
        };
        if (needed(false) > *room && needed(true) > *room) {
            throw Refusal(error_of_the_computer(Converted::computer_full));
        }
    }

    // The name the song is known by after the write: the original's where it stays, else `source_name`.
    std::string leave_out(int song, int parent, std::string source_name) {
        PlannedEntry& wanted = changeable(song);
        std::vector<int>& siblings = changeable(parent).children;
        const auto at = std::ranges::find(siblings, song);
        if (wanted.replaces == no_entry) {
            siblings.erase(at);
        } else {
            PlannedEntry& original = changeable(wanted.replaces);
            original.deleted = false;
            original.parent = parent;
            original.name = free_name(parent, song, fs::path(wanted.name).stem().string(),
                                      fs::path(seen(original.on_drive).name).extension().string());
            *at = wanted.replaces;
            source_name = original.name;
        }
        wanted.parent = no_entry;
        return source_name;
    }

    // The converted name's stem with the original's own ending; where the folder holds that name already (a new file
    // took the name the conversion freed) or the drive cannot hold it, the first of "stem (2)", "stem (3)" and on that is
    // free, its stem cut where it is too long. None of them: the write is refused by that name, before anything on the
    // drive changed.
    [[nodiscard]] std::string free_name(int parent, int song, const std::string& stem, const std::string& ending) const {
        std::set<QString> taken;
        for (const int sibling : planned(parent).children) {
            if (sibling != song) {
                taken.insert(key_of(planned(sibling).name));
            }
        }
        const std::string first = stem + ending;
        int tries = 0;
        const auto is_taken = [&](const QString& name) {
            const bool fits = !taken.contains(name_key(name)) && fault_in(name, place_of(parent, false)) == NameFault::none;
            // A stem that is at fault itself stays so under every number.
            if (!fits && ++tries == most_name_copies) {
                throw Refusal({ErrorKind::same_names, first});
            }
            return !fits;
        };
        return QFile::encodeName(tidystick::free_name(QFile::decodeName(first.c_str()), false, is_taken)).toStdString();
    }

    // Every folder before what is in it.
    void list_wanted() {
        m_wanted.push_back(top_entry);
        std::set<int> listed{top_entry};
        std::size_t next = 0;
        while (next < m_wanted.size()) {
            const std::vector<int>& children = planned(m_wanted[next++]).children;
            for (const int child : children) {
                if (!listed.insert(child).second) {
                    throw std::logic_error("the plan hangs an entry on itself");
                }
                m_wanted.push_back(child);
            }
        }
        m_locations.resize(m_plan.size());
        // Where the entries of the drive are now: those that stay or move, and those that go.
        std::vector<int> on_drive_now;
        for (const int entry : m_wanted) {
            if (planned(entry).deleted) {
                throw std::logic_error("the plan hangs an entry that it deletes");
            }
            on_drive_now.push_back(entry);
        }
        for (std::size_t entry = 0; entry < m_plan.size(); ++entry) {
            if (m_plan[entry].deleted) {
                on_drive_now.push_back(static_cast<int>(entry));
            }
        }
        for (const int entry : on_drive_now) {
            if (planned(entry).on_drive != no_entry &&
                !m_entry_of_seen.emplace(planned(entry).on_drive, entry).second) {
                throw std::logic_error("the plan holds an entry of the drive twice");
            }
        }
        check_complete();
        for (const auto& [on_drive, entry] : m_entry_of_seen) {
            const int parent = seen(on_drive).parent;
            const auto found = m_entry_of_seen.find(parent);
            location(entry) = {.exists = true,
                               .parent = found == m_entry_of_seen.end() ? no_entry : found->second,
                               .name = seen(on_drive).name};
        }
    }

    // An entry of the drive that is neither kept nor marked deleted is a mistake of the plan, and is never deleted.
    void check_complete() const {
        if (m_entry_of_seen.size() != m_seen.entries.size() ||
            (!m_entry_of_seen.empty() && std::cmp_greater_equal(m_entry_of_seen.rbegin()->first, m_seen.entries.size()))) {
            throw std::logic_error("the plan leaves out an entry of the drive");
        }
    }

    // Which marked entries go before anything else is written, and which only when what replaces them is in place:
    // those a new entry takes the name of, what lies in them, and the folders that something is still to leave.
    void sort_out_deletions() {
        std::set<std::pair<int, QString>> new_names;
        for (const int folder : m_wanted) {
            for (const int entry : planned(folder).children) {
                if (planned(entry).on_drive == no_entry) {
                    new_names.emplace(folder, key_of(planned(entry).name));
                }
            }
        }
        std::vector<bool> goes(m_seen.entries.size());
        for (const auto& [on_drive, entry] : m_entry_of_seen) {
            goes[static_cast<std::size_t>(on_drive)] = planned(entry).deleted;
        }
        // A file of the drive that a converted song replaces goes once that is whole on the drive, and the folders it
        // is in that go with it are still needed until then.
        std::vector<bool> replaced(m_seen.entries.size());
        for (const int entry : m_wanted) {
            if (planned(entry).replaces != no_entry) {
                replaced[static_cast<std::size_t>(planned(planned(entry).replaces).on_drive)] = true;
            }
        }
        // The folders come before what is in them: a name taken by one holds for what is in it.
        std::vector<bool> late(m_seen.entries.size());
        std::vector<bool> holds_kept(m_seen.entries.size());
        for (std::size_t on_drive = 0; on_drive < m_seen.entries.size(); ++on_drive) {
            const int parent = seen(static_cast<int>(on_drive)).parent;
            if (!goes[on_drive]) {
                for (int up = parent; up != no_entry && goes[static_cast<std::size_t>(up)]; up = seen(up).parent) {
                    holds_kept[static_cast<std::size_t>(up)] = true;
                }
                continue;
            }
            const int entry = m_entry_of_seen.at(static_cast<int>(on_drive));
            late[on_drive] = replaced[on_drive] ||
                             (goes[static_cast<std::size_t>(parent)]
                                  ? late[static_cast<std::size_t>(parent)]
                                  : new_names.contains({location(entry).parent, key_of(location(entry).name)}));
            if (replaced[on_drive]) {
                for (int up = parent; up != no_entry && goes[static_cast<std::size_t>(up)]; up = seen(up).parent) {
                    holds_kept[static_cast<std::size_t>(up)] = true;
                }
            }
        }
        // Children before the folders they are in.
        for (std::size_t on_drive = m_seen.entries.size(); on_drive-- > 0;) {
            if (!goes[on_drive]) {
                continue;
            }
            const int entry = m_entry_of_seen.at(static_cast<int>(on_drive));
            if (late[on_drive] || holds_kept[on_drive]) {
                m_delete_after.push_back(static_cast<int>(on_drive));
                m_present_names.emplace(location(entry).parent, key_of(location(entry).name));
            } else {
                m_delete_first.push_back(static_cast<int>(on_drive));
            }
        }
    }

    // An entry with another drive mounted on it cannot be renamed or deleted (busy): it stays as and where it is, in a
    // folder whose order is not set, as that renames every entry in it. The folders it is in may move. Nothing comes into
    // it either: a copy there would cross drives and fail halfway, after the moves and first deletions ran.
    void check_other_drives() const {
        // A rescue folder goes once its files are back in their places.
        for (const RescueFolder& rescue : whole_rescue_folders(m_root)) {
            if (const auto inside = rescue.other_drive_inside()) {
                throw Refusal({ErrorKind::drive_inside_stays, path_from_top(m_root, *inside)});
            }
        }
        for (const auto& [on_drive, entry] : m_entry_of_seen) {
            if (!seen(on_drive).other_drive) {
                continue;
            }
            const std::string path = path_of(m_seen, on_drive).string();
            if (planned(entry).deleted) {
                throw Refusal({ErrorKind::drive_inside, path});
            }
            if (!is_in_place(entry) || !keeps_its_order(planned(entry).parent) ||
                (seen(on_drive).folder && !planned(entry).children.empty())) {
                throw Refusal({ErrorKind::drive_inside_stays, path});
            }
        }
    }

    void check_names() const {
        for (const int folder : m_wanted) {
            // Two names the drive holds side by side already differ enough for it.
            std::map<QString, bool> stays_of_name;
            for (const int entry : planned(folder).children) {
                const std::string& name = planned(entry).name;
                const bool stays = is_in_place(entry);
                // A new or renamed entry must be a name the drive can hold at all.
                if (!stays &&
                    fault_in(QFile::decodeName(name.c_str()), place_of(folder, planned(entry).folder)) !=
                        NameFault::none) {
                    throw std::logic_error("the plan names an entry the drive cannot hold");
                }
                const auto [other, is_new] = stays_of_name.emplace(key_of(name), stays);
                if (!is_new && !(stays && other->second)) {
                    throw Refusal({ErrorKind::same_names, name});
                }
            }
        }
    }

    // Where an entry of the plan stands, for the drive's rules of a name: the names from the top folder down to
    // the folder it is in.
    [[nodiscard]] Place place_of(int folder, bool is_folder) const {
        Place place;
        place.folder = is_folder;
        for (int at = folder; at != top_entry; at = planned(at).parent) {
            place.path.prepend(QFile::decodeName(planned(at).name.c_str()));
        }
        return place;
    }

    // The drive would be locked from then on, an interrupted run's work folders still on it. That counts for every place
    // an entry has while arrange() moves one after the other.
    void check_boot_files() {
        m_turns.resize(m_plan.size());
        for (std::size_t turn = 0; turn < m_wanted.size(); ++turn) {
            m_turns[static_cast<std::size_t>(m_wanted[turn])] = turn;
        }
        for (const int entry : m_wanted) {
            if (!planned(entry).folder) {
                check_boot_file(entry);
            }
        }
    }

    void check_boot_file(int file) const {
        // A path from an entry down to the file, and the turns between which the drive holds it: those of the last entry
        // in it that has moved and of the first that has not.
        struct Partial {
            int entry = no_entry;
            QStringList path;
            std::size_t moved = 0;
            std::size_t not_moved = std::numeric_limits<std::size_t>::max();
        };
        std::vector<Partial> waiting{{.entry = file, .path = {}}};
        while (!waiting.empty()) {
            const Partial partial = std::move(waiting.back());
            waiting.pop_back();
            if (partial.moved >= partial.not_moved) {
                continue;
            }
            if (partial.entry == top_entry) {
                check_boot_path(file, partial.path, partial.not_moved != Partial().not_moved);
                continue;
            }
            if (partial.path.size() == deepest_boot_file) {
                continue;
            }
            const auto above = [&partial](int parent, const std::string& name) {
                Partial next = partial;
                next.entry = parent;
                next.path.prepend(QFile::decodeName(name.c_str()));
                return next;
            };
            const std::size_t turn = m_turns[static_cast<std::size_t>(partial.entry)];
            const Location& now = m_locations.at(static_cast<std::size_t>(partial.entry));
            // A folder that is deleted stays where and as it is until it goes: it has no place of its own to come to.
            const bool goes = planned(partial.entry).deleted;
            const bool moves = !goes && !is_in_place(partial.entry);
            Partial after = goes ? above(now.parent, now.name)
                                 : above(planned(partial.entry).parent, planned(partial.entry).name);
            after.moved = moves ? std::max(after.moved, turn) : after.moved;
            waiting.push_back(std::move(after));
            // New files come when everything has moved.
            if (moves && now.exists && planned(file).on_drive != no_entry) {
                Partial before = above(now.parent, now.name);
                before.not_moved = std::min(before.not_moved, turn);
                waiting.push_back(std::move(before));
            }
        }
    }

    void check_boot_path(int file, const QStringList& path, bool on_the_way) const {
        if (!is_boot_file(path)) {
            return;
        }
        if (on_the_way) {
            throw Refusal({ErrorKind::boot_file_on_the_way, planned(file).name});
        }
        throw Refusal({ErrorKind::boot_file, QFile::encodeName(path.join(u'/')).toStdString()});
    }

    void check_sources() {
        for (const int entry : m_wanted) {
            if (planned(entry).folder || planned(entry).on_drive != no_entry) {
                continue;
            }
            const struct stat status = check_readable(planned(entry).source, planned(entry).name);
            const auto size = static_cast<std::uintmax_t>(status.st_size);
            if (size > largest_fat_file && is_fat(m_root)) {
                throw Refusal({ErrorKind::file_too_large, planned(entry).name});
            }
            m_file_sizes.push_back(size);
            m_bytes_total += size;
        }
        if (!m_file_sizes.empty() || !m_rescued.empty()) {
            m_copies.check_name();
        }
    }

    // The files of the drive that may be on the clusters of TIDYSTK.TMP, as a pull under 1.2.4 or before left it. One that a
    // rescue folder holds is safe there.
    void find_sharers() {
        for (std::size_t entry = 0; entry < m_seen.entries.size(); ++entry) {
            if (!seen(static_cast<int>(entry)).folder && is_rescued(m_seen, static_cast<int>(entry))) {
                m_rescued.push_back(static_cast<int>(entry));
                m_bytes_total += seen(static_cast<int>(entry)).size;
            }
        }
        if (!is_unfinished_copy(m_root / unfinished_copy)) {
            return;
        }
        m_leftover.emplace(m_root);
        std::vector<int> others;
        for (std::size_t entry = 0; entry < m_seen.entries.size(); ++entry) {
            if (!seen(static_cast<int>(entry)).folder && !std::ranges::contains(m_rescued, static_cast<int>(entry))) {
                others.push_back(static_cast<int>(entry));
            }
        }
        const LeftoverCopy::Sharers found = m_leftover->sharers(m_seen, others, m_stop);
        m_sharers = found.files;
        m_leftover_stays = found.stays || std::ranges::any_of(found.unreadable, [this](int on_drive) {
            return !planned(m_entry_of_seen.at(on_drive)).deleted;
        });
    }

    [[nodiscard]] bool goes_before_the_rescue(int on_drive) const {
        return !seen(on_drive).folder && !std::ranges::contains(m_sharers, on_drive);
    }

    [[nodiscard]] bool goes_before_the_rescued(int on_drive) const {
        return !seen(on_drive).folder && !is_rescued(m_seen, on_drive) && !is_beside_a_work_folder(on_drive);
    }

    // What waits in the work folder was listed under a name that is free beside this one: it comes back under that name only
    // while this one is there.
    [[nodiscard]] bool is_beside_a_work_folder(int on_drive) const {
        return has_work_folder(m_root / readable_path_of(m_seen, seen(on_drive).parent));
    }

    // Before all else: every file on its clusters is deleted with it.
    [[nodiscard]] bool leftover_goes_first() const {
        return sharers_to_rescue().empty() &&
               std::ranges::none_of(m_sharers, [this](int on_drive) { return is_beside_a_work_folder(on_drive); });
    }

    std::vector<int> taken_from_first_deletions(const std::function<bool(int)>& goes_now) {
        const auto others = std::ranges::stable_partition(m_delete_first, goes_now).begin();
        std::vector<int> now(m_delete_first.begin(), others);
        m_delete_first.erase(m_delete_first.begin(), others);
        return now;
    }

    // Those that nothing takes the place of go together with TIDYSTK.TMP.
    [[nodiscard]] std::vector<int> sharers_to_rescue() const {
        std::vector<int> files;
        std::ranges::copy_if(m_sharers, std::back_inserter(files),
                             [this](int on_drive) { return !std::ranges::contains(m_delete_first, on_drive); });
        return files;
    }

    [[nodiscard]] bool is_in_place(int entry) const {
        const PlannedEntry& wanted = planned(entry);
        return wanted.on_drive != no_entry && seen(wanted.on_drive).name == wanted.name &&
               (entry == top_entry || seen(wanted.on_drive).parent == planned(wanted.parent).on_drive);
    }

    // Of the entries of the top folder that stay there until the new ones come.
    [[nodiscard]] Names names_on_drive_in_the_top() const {
        Names names;
        for (const int entry : seen(top_entry).children) {
            // Gone before anything arrives.
            if (!std::ranges::contains(m_delete_first, entry)) {
                names.push_back(seen(entry).name);
            }
        }
        return names;
    }

    // The files, the folders that get longer, and what setting the order of any folder then takes.
    void check_space() {
        struct statvfs system{};
        if (statvfs(m_root.c_str(), &system) != 0) {
            throw last_error("statvfs");
        }
        const std::uintmax_t cluster = system.f_frsize;
        std::uintmax_t for_files = 0;
        for (const std::uintmax_t size : m_file_sizes) {
            for_files += (size + cluster - 1) / cluster;
        }
        // What is deleted first makes room for the rest.
        std::uintmax_t freed = 0;
        for (const int on_drive : m_delete_first) {
            freed += seen(on_drive).folder ? 0 : (seen(on_drive).size + cluster - 1) / cluster;
        }
        std::uintmax_t for_order = 0;
        for (const int folder : m_wanted) {
            if (!planned(folder).folder || keeps_its_order(folder)) {
                continue;
            }
            const bool grows = planned(folder).on_drive == no_entry || has_arrivals(folder);
            const std::uintmax_t clusters = clusters_to_order(names_of(folder), cluster);
            for_files += grows ? clusters : 0;
            for_order = std::max(for_order, clusters);
            if (folder == top_entry) {
                check_top_folder();
            }
        }
        // Every copy goes through the copy folder in the top folder, whatever folder it is for: a FAT16 top folder that
        // is full refuses it only once the moves and first deletions have run, so it is checked here, with one more
        // slot for that folder.
        if (!m_file_sizes.empty()) {
            check_fixed_slots(m_root, names_of(top_entry), slots_of_ours());
        }
        for_files += m_file_sizes.empty() ? 0 : clusters_of_the_copy_folder;
        const auto clusters_of = [cluster](std::uintmax_t bytes) { return (bytes + cluster - 1) / cluster; };
        // What an interrupted run left goes before all.
        std::uintmax_t available = system.f_bavail + clusters_of_worthless_copies(m_root, cluster);
        const bool leftover_makes_room = m_leftover && !m_leftover_stays && m_sharers.empty();
        available += leftover_makes_room ? clusters_of(m_leftover->size()) : 0;
        check_space_for_the_rescued(available, clusters_of);
        if (m_leftover && !m_leftover_stays && !m_sharers.empty()) {
            // The rescued files stand beside the old ones for a while. TIDYSTK.TMP makes no room: its clusters are those of
            // some of them.
            std::uintmax_t needed = clusters_of_the_copy_folder + clusters_of_the_rescue_folders;
            for (const int on_drive : sharers_to_rescue()) {
                needed += clusters_of(seen(on_drive).size) + folder_clusters_of_a_rescued_file;
            }
            std::uintmax_t freed_before = 0;
            for (const int on_drive : m_delete_first) {
                freed_before += goes_before_the_rescue(on_drive) ? clusters_of(seen(on_drive).size) : 0;
            }
            // What an interrupted run rescued comes back before: onto its clusters, it may be, and with the bytes they had, so
            // that nothing tells. The next run looks again.
            const bool can_be_rescued = available + freed_before >= needed && m_copies.can_have_its_name();
            m_leftover_stays = (!m_rescued.empty() && !leftover_goes_first()) || (!sharers_to_rescue().empty() && !can_be_rescued);
        }
        if (!m_leftover_stays) {
            for (const int on_drive : sharers_to_rescue()) {
                m_bytes_total += bytes_of_a_rescue(on_drive);
            }
        }
        if (available + freed < for_files + for_order) {
            throw Refusal({m_file_sizes.empty() ? ErrorKind::no_space_to_order : ErrorKind::no_space_for_files});
        }
    }

    // One after the other comes back, and then its rescued one goes.
    void check_space_for_the_rescued(std::uintmax_t available, const std::function<std::uintmax_t(std::uintmax_t)>& clusters_of) const {
        for (const int on_drive : m_delete_first) {
            // On clusters of TIDYSTK.TMP it makes no room to count on.
            available += goes_before_the_rescued(on_drive) && !std::ranges::contains(m_sharers, on_drive) ? clusters_of(seen(on_drive).size) : 0;
        }
        std::uintmax_t largest = 0;
        for (const int on_drive : m_rescued) {
            const std::uintmax_t clusters = clusters_of(seen(on_drive).size);
            largest = std::max(largest, clusters);
            // An old one at its place goes before. Beside TIDYSTK.TMP it makes no room of its own.
            const fs::path place = place_of_rescued(on_drive);
            available += !m_leftover && gives_way_to(place, m_root / readable_path_of(m_seen, on_drive)) ? clusters_of(fs::file_size(place)) : 0;
        }
        if (!m_rescued.empty() && available < largest + clusters_of_the_copy_folder) {
            throw Refusal({ErrorKind::no_space_for_files});
        }
    }

    [[nodiscard]] bool has_arrivals(int folder) const {
        return std::ranges::any_of(planned(folder).children, [this](int entry) { return !is_in_place(entry); });
    }

    // Nothing comes, and what stays follows each other as it does now: no order is set there.
    [[nodiscard]] bool keeps_its_order(int folder) const {
        if (planned(folder).on_drive == no_entry || has_arrivals(folder)) {
            return false;
        }
        // A rescued file may come back to another place in its folder.
        const auto is_in_it = [&](int file) { return seen(file).parent == planned(folder).on_drive; };
        if (std::ranges::any_of(m_sharers, is_in_it) || std::ranges::any_of(m_rescued, is_in_it)) {
            return false;
        }
        // An interrupted run may have left a work folder in it: what is in it now is not the seen order.
        if (has_work_folder(path_of_seen(planned(folder).on_drive))) {
            return false;
        }
        std::vector<int> wanted;
        std::ranges::transform(planned(folder).children, std::back_inserter(wanted),
                               [this](int entry) { return planned(entry).on_drive; });
        std::vector<int> staying = seen(planned(folder).on_drive).children;
        const std::set<int> stays(wanted.begin(), wanted.end());
        std::erase_if(staying, [&stays](int entry) { return !stays.contains(entry); });
        return wanted == staying;
    }

    // Beside the entries of the plan: the copy folder while files are copied, and TIDYSTK.TMP where it stays.
    [[nodiscard]] std::uintmax_t slots_of_ours() const {
        return (m_file_sizes.empty() ? 0 : slots_of_a_name_of_ours) + (m_leftover ? slots_of_a_name_of_ours : 0);
    }

    // Entries come before others have left: for a while there may be all of them, and those of ours.
    void check_top_folder() const {
        // TIDYSTK.TMP may stay for want of room for a rescue, which shows only once deletions have run.
        const bool leftover_may_stay = m_leftover && (m_leftover_stays || !leftover_goes_first());
        check_fixed_slots(m_root, names_of(top_entry), leftover_may_stay ? slots_of_a_name_of_ours : 0);
        if (!has_arrivals(top_entry)) {
            return;
        }
        Names names = names_on_drive_in_the_top();
        for (const int entry : planned(top_entry).children) {
            if (!is_in_place(entry)) {
                names.push_back(planned(entry).name);
            }
        }
        check_fixed_slots(m_root, names, slots_of_ours());
    }

    [[nodiscard]] Names names_of(int folder) const {
        Names names;
        for (const int entry : planned(folder).children) {
            names.push_back(planned(entry).name);
        }
        return names;
    }

    [[nodiscard]] fs::path path_of_seen(int on_drive) const {
        const fs::path inner = path_of(m_seen, on_drive);
        return inner.empty() ? m_root : m_root / inner;
    }

    [[nodiscard]] fs::path path_now(int entry) {
        fs::path path;
        for (int at = entry; at != top_entry; at = location(at).parent) {
            const fs::path name = location(at).parked ? fs::path(first_work_folder) / location(at).name
                                                      : fs::path(location(at).name);
            path = path.empty() ? name : name / path;
        }
        return path.empty() ? m_root : m_root / path;
    }

    // Folders before what is in them, so the folder an entry goes to is in its place already and never inside it.
    void arrange() {
        // Again, as files may have been deleted since.
        report(WritePhase::moving);
        std::multiset<std::pair<int, QString>> taken;
        for (const int entry : m_wanted) {
            if (entry != top_entry && location(entry).exists) {
                taken.emplace(location(entry).parent, key_of(location(entry).name));
            }
        }
        for (const int entry : m_wanted) {
            // A stop with entries parked would leave them in a work folder: only while none waits there.
            if (m_parked_in.empty()) {
                stop_if_asked();
            }
            const PlannedEntry& wanted = planned(entry);
            const Location now = location(entry);
            if (entry == top_entry || is_in_place(entry) || (!now.exists && !wanted.folder)) {
                continue;
            }
            const fs::path from = now.exists ? path_now(entry) : fs::path();
            const bool parked = taken.contains({wanted.parent, key_of(wanted.name)}) ||
                                m_present_names.contains({wanted.parent, key_of(wanted.name)});
            if (parked) {
                make_work_folder(path_now(wanted.parent), first_work_folder);
                m_parked_in.insert(wanted.parent);
            }
            location(entry) = {.exists = true, .parent = wanted.parent, .name = wanted.name, .parked = parked};
            if (now.exists) {
                move_entry(from, path_now(entry));
                taken.erase(taken.find({now.parent, key_of(now.name)}));
            } else if (!make_folder(path_now(entry))) {
                throw Refusal({ErrorKind::changed});
            }
            if (!parked) {
                taken.emplace(wanted.parent, key_of(wanted.name));
            }
        }
        // The moves are on the drive before anything else renames: a pull here finds them whole, not half a rename.
        write_back();
        // What is to go still holds names that these wait for.
        if (m_delete_after.empty()) {
            bring_parked_back();
        }
    }

    static QString key_of(const std::string& name) { return name_key(QFile::decodeName(name.c_str())); }

    // A new entry that waits for the old one of its name to go is a copy, and its source is still there: it is made again
    // by the next run, where it would come back as "name (2)" and be copied twice.
    void remove_parked_copies() {
        for (const int folder : m_parked_in) {
            for (const int entry : planned(folder).children) {
                if (location(entry).parked && is_new_throughout(entry)) {
                    std::error_code ignored;
                    fs::remove_all(path_now(entry), ignored);
                    location(entry).exists = false;
                }
            }
        }
    }

    [[nodiscard]] bool is_new_throughout(int top) const {
        std::vector<int> waiting{top};
        while (!waiting.empty()) {
            const PlannedEntry& next = planned(waiting.back());
            waiting.pop_back();
            if (next.on_drive != no_entry) {
                return false;
            }
            waiting.insert(waiting.end(), next.children.begin(), next.children.end());
        }
        return true;
    }

    void bring_parked_back() {
        while (!m_parked_in.empty()) {
            bring_back_one(*m_parked_in.begin());
        }
    }

    // After a failure: each folder on its own, so that one that throws does not leave the others' entries parked.
    void bring_parked_back_after_a_failure() {
        const std::vector<int> folders(m_parked_in.begin(), m_parked_in.end());
        for (const int folder : folders) {
            try {
                bring_back_one(folder);
            } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): it stays in the work folder, for the next run to find
            }
        }
    }

    void bring_back_one(int folder) {
        bring_back(path_now(folder), names_of(folder));
        for (const int entry : planned(folder).children) {
            location(entry).parked = false;
        }
        m_parked_in.erase(folder);
    }

    // An entry of the drive that waits in a work folder goes back to the place it was seen at, under its seen
    // name, whatever the plan wanted for it; folders before what is in them. One that cannot go back stays for
    // the next run to find.
    void restore_parked_seen() {
        for (const int entry : m_wanted) {
            if (!location(entry).parked || planned(entry).on_drive == no_entry) {
                continue;
            }
            try {
                const int on_drive = planned(entry).on_drive;
                const auto parent = m_entry_of_seen.find(seen(on_drive).parent);
                // A folder deleted meanwhile has no place to come back to; another may have its name now.
                if (parent == m_entry_of_seen.end() || !location(parent->second).exists) {
                    continue;
                }
                // Into the folder it was seen in, wherever that folder stands now: the plan may have moved or
                // renamed it.
                move_entry(path_now(entry), path_now(parent->second) / seen(on_drive).name);
                location(entry) = {.exists = true, .parent = parent->second, .name = seen(on_drive).name, .parked = false};
            } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): it stays in the work folder, for the next run to find
            }
        }
    }

    // In the order of the list, so that the files that come first are the ones there after a stop.
    void copy_files() {
        std::vector<int> waiting{top_entry};
        while (!waiting.empty()) {
            const int entry = waiting.back();
            waiting.pop_back();
            const PlannedEntry& wanted = planned(entry);
            if (!wanted.folder && wanted.on_drive == no_entry) {
                copy(entry);
            }
            waiting.insert(waiting.end(), wanted.children.rbegin(), wanted.children.rend());
        }
    }

    // Where a rescued file belongs before anything is brought back.
    [[nodiscard]] fs::path place_of_rescued(int on_drive) const {
        fs::path inner = seen(on_drive).name;
        int folder = seen(on_drive).parent;
        for (; folder != top_entry && is_rescued(m_seen, folder); folder = seen(folder).parent) {
            inner = fs::path(seen(folder).name) / inner;
        }
        return m_root / readable_path_of(m_seen, folder) / inner;
    }

    // The old files may still be in their places, on clusters that TIDYSTK.TMP holds too: they go, as the rescued ones are
    // whole.
    void remove_old_ones_of_the_rescued() {
        for (const int on_drive : m_rescued) {
            const fs::path place = place_of_rescued(on_drive);
            struct stat status{};
            if (lstat(place.c_str(), &status) != 0) {
                continue;
            }
            // Another program put it there meanwhile.
            if (!gives_way_to(place, m_root / readable_path_of(m_seen, on_drive))) {
                throw Refusal({ErrorKind::changed});
            }
            Removals().remove(place, false);
        }
    }

    void remove_leftover(const LeftoverCopy& leftover) {
        leftover.remove();
        m_leftover.reset();
        write_back();
        // Where a removed file had the same clusters they are freed twice, which Linux takes on exFAT; on FAT it makes the
        // drive read-only until it is plugged in again. Everything on it is whole.
        struct statvfs system{};
        if (statvfs(m_root.c_str(), &system) != 0 || (system.f_flag & ST_RDONLY) != 0) {
            throw Refusal({ErrorKind::drive_failed});
        }
    }

    // What a run left that was interrupted once its rescue folder was whole.
    void finish_the_rescue() {
        const std::vector<RescueFolder> folders = whole_rescue_folders(m_root);
        if (folders.empty()) {
            return;
        }
        remove_old_ones_of_the_rescued();
        for (std::size_t entry = 0; entry < m_seen.entries.size(); ++entry) {
            const int on_drive = static_cast<int>(entry);
            if (!is_rescued(m_seen, on_drive)) {
                continue;
            }
            if (!seen(on_drive).folder) {
                bring_rescued_back(on_drive, m_root / readable_path_of(m_seen, on_drive), place_of_rescued(on_drive));
            } else if (!make_folder(place_of_rescued(on_drive))) {
                throw Refusal({ErrorKind::changed});
            }
        }
        for (const RescueFolder& folder : folders) {
            folder.remove();
        }
        remove_copy_folder();
        write_back();
    }

    // By a copy, not by a rename: no pull leaves it under two names on the same clusters, or under none.
    void bring_rescued_back(int on_drive, const fs::path& rescued, const fs::path& place) {
        m_copies.make();
        copy_whole(rescued, m_copies.file(), seen(on_drive).name);
        m_copies.hand_over(place);
        write_back();
        struct stat status{};
        if (lstat(place.c_str(), &status) != 0) {
            throw last_error("stat");
        }
        m_dates_of_copies[on_drive] = status.st_mtim.tv_sec;
        Removals().remove(rescued, false);
    }

    // Not the user's, which the deletions may have emptied.
    void remove_copy_folder() const {
        if (!contains_own_name(m_listed_in_top, copy_folder)) {
            m_copies.remove();
        }
    }

    // Into the rescue folder and back.
    [[nodiscard]] std::uintmax_t bytes_of_a_rescue(int on_drive) const { return 2 * seen(on_drive).size; }

    // Gives each file that is on the clusters of TIDYSTK.TMP others, then removes TIDYSTK.TMP. All of them are whole in a
    // rescue folder before the first old one goes, and nothing is written from then on until TIDYSTK.TMP is gone: some of its
    // clusters are free by then. Where they cannot be rescued TIDYSTK.TMP stays, which harms nothing.
    void rescue_sharers(LeftoverCopy& leftover) {
        const std::vector<int> files = sharers_to_rescue();
        std::optional<RescueFolder> rescue;
        // What came back until now may have come to its clusters, and is none of those found on them: the next run looks again.
        m_leftover_stays = leftover.is_written_over();
        if (!m_leftover_stays && !files.empty()) {
            rescue = made_rescue_folder(files, leftover);
            m_leftover_stays = !rescue;
        }
        if (m_leftover_stays) {
            for (const int on_drive : files) {
                m_bytes_total -= bytes_of_a_rescue(on_drive);
            }
            return;
        }
        for (const int on_drive : m_sharers) {
            if (!is_as_seen(on_drive)) {
                throw Refusal({ErrorKind::changed});
            }
        }
        if (rescue) {
            rescue->mark_whole();
        }
        {
            // Their names go before TIDYSTK.TMP: what a pull leaves of them holds clusters that are not free.
            Removals removals;
            for (const int on_drive : m_sharers) {
                removals.remove(path_of_seen(on_drive), false);
                if (std::erase(m_delete_first, on_drive) > 0) {
                    location(m_entry_of_seen.at(on_drive)).exists = false;
                    ++m_counts.entries_deleted;
                }
            }
            removals.write_back();
        }
        // One that is not whole held clusters of TIDYSTK.TMP.
        remove_worthless_copies(m_root, m_listed_in_top);
        remove_leftover(leftover);
        if (rescue) {
            for (const int on_drive : files) {
                bring_rescued_back(on_drive, rescue->path() / path_of(m_seen, on_drive), path_of_seen(on_drive));
            }
            rescue->remove();
            remove_copy_folder();
            write_back();
        }
    }

    // A rescue folder with the files in it, none of its clusters one of TIDYSTK.TMP; none when that cannot be had. Some of
    // TIDYSTK.TMP's clusters may be free, and what is written there would be freed with it: everything is written once to
    // see whether TIDYSTK.TMP changes, first full of a text that nothing else on the drive holds. If it does, that folder
    // stays on those clusters, with a file for the rest of them, and the next one is tried.
    [[nodiscard]] std::optional<RescueFolder> made_rescue_folder(const std::vector<int>& files, LeftoverCopy& leftover) {
        const std::uintmax_t bytes_done = m_bytes_done;
        try {
            for (const char* name : rescue_folders) {
                RescueFolder folder(m_root / name);
                // One of the user's may hold nothing any more that tells it from ours.
                if (contains_own_name(m_listed_in_top, name) || !folder.make()) {
                    continue;
                }
                const std::string trial = trial_text();
                for (const int on_drive : files) {
                    folder.make_folders_for(path_of(m_seen, on_drive));
                    fill(folder.path() / path_of(m_seen, on_drive), seen(on_drive).size, trial);
                }
                write_back();
                if (leftover.is_written_over()) {
                    fill(folder.path() / unfinished_copy, leftover.size(), trial);
                    write_back();
                    static_cast<void>(leftover.is_written_over());
                    continue;
                }
                for (const int on_drive : files) {
                    copy_whole(path_of_seen(on_drive), folder.path() / path_of(m_seen, on_drive), seen(on_drive).name, 0);
                }
                write_back();
                return folder;
            }
        } catch (const Refusal& refusal) {
            if (refusal.error().kind != ErrorKind::no_space_for_files && refusal.error().kind != ErrorKind::source_unreadable) {
                throw;
            }
        } catch (const std::system_error& error) {
            if (error.code() != std::errc::no_space_on_device) {
                throw;
            }
        }
        remove_worthless_copies(m_root, m_listed_in_top);
        m_bytes_done = bytes_done;
        return std::nullopt;
    }

    [[nodiscard]] static std::string trial_text() {
        std::random_device random;
        std::string text(trial_bytes, '\0');
        std::ranges::generate(text, [&random] { return static_cast<char>(random()); });
        return text;
    }

    void fill(const fs::path& path, std::uintmax_t size, const std::string& text) {
        OpenFile file(path, O_WRONLY | O_CREAT | O_EXCL);
        if (!file.is_open()) {
            throw last_error("create");
        }
        std::string chunk;
        while (chunk.size() < copy_chunk_bytes) {
            chunk += text;
        }
        for (std::uintmax_t left = size; left > 0;) {
            stop_if_asked();
            report(WritePhase::copying, path.filename().string());
            const std::size_t count = std::min<std::uintmax_t>(left, chunk.size());
            write_all(file, std::span(chunk).first(count), path.filename().string());
            write_back_some(file, count);
            left -= count;
        }
        file.close_checked();
    }

    // In a folder of our own until it is whole: a part of a file never passes for the file.
    void copy(int entry) {
        const PlannedEntry& wanted = planned(entry);
        m_copies.make();
        copy_whole(wanted.source, m_copies.file(), wanted.name);
        // The name may be that of an entry that goes once everything is copied.
        const bool parked = m_present_names.contains({wanted.parent, key_of(wanted.name)});
        if (parked) {
            make_work_folder(path_now(wanted.parent), first_work_folder);
            m_parked_in.insert(wanted.parent);
        }
        location(entry) = {.exists = true, .parent = wanted.parent, .name = wanted.name, .parked = parked};
        m_copies.hand_over(path_now(entry));
        ++m_counts.files_copied;
    }

    // The file is on the drive when this returns, before it gets its name: a pull until then can leave the copy folder with
    // it in, whole or not, never a short file under the name it is to have.
    void copy_whole(const fs::path& from, const fs::path& to, const std::string& name, int if_new = O_CREAT | O_EXCL) {
        const OpenFile source(from, O_RDONLY | O_NONBLOCK);
        struct stat status{};
        if (!source.is_open() || fstat(source.get(), &status) != 0 || !S_ISREG(status.st_mode)) {
            throw Refusal({ErrorKind::source_unreadable, name});
        }
        OpenFile target(to, O_WRONLY | if_new);
        if (!target.is_open()) {
            throw last_error("create");
        }
        copy_bytes(source, target, static_cast<std::uintmax_t>(status.st_size), name);
        const std::array<timespec, 2> times{status.st_atim, status.st_mtim};
        // A date the drive cannot hold is no reason to stop.
        static_cast<void>(futimens(target.get(), times.data()));
        // All of the drive first: on exFAT an fsync alone writes the file's entry before the drive's list of its free clusters,
        // and a pull between them leaves the file on clusters that count as free.
        if (syncfs(target.get()) != 0 || fsync(target.get()) != 0) {
            throw last_error("write back");
        }
        m_bytes_in_memory = 0;
        target.close_checked();
    }

    // Refuses a source that is not `size` long to its end: another program cuts it or still writes it, and a part of a
    // file never passes for the file.
    void copy_bytes(const OpenFile& source, const OpenFile& target, std::uintmax_t size, const std::string& name) {
        std::vector<char> chunk(copy_chunk_bytes);
        std::uintmax_t copied = 0;
        while (true) {
            stop_if_asked();
            report(WritePhase::copying, name);
            const ssize_t count = read(source.get(), chunk.data(), chunk.size());
            if (count == 0) {
                if (copied != size) {
                    throw Refusal({ErrorKind::source_unreadable, name});
                }
                return;
            }
            if (count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw Refusal({ErrorKind::source_unreadable, name});
            }
            copied += static_cast<std::uintmax_t>(count);
            // At once: one that grows as fast as it is read has no end.
            if (copied > size) {
                throw Refusal({ErrorKind::source_unreadable, name});
            }
            write_all(target, std::span(chunk).first(static_cast<std::size_t>(count)), name);
            m_bytes_done += static_cast<std::uintmax_t>(count);
            write_back_some(target, static_cast<std::uintmax_t>(count));
        }
    }

    // Of all files together: most are smaller than what may wait.
    void write_back_some(const OpenFile& written, std::uintmax_t bytes) {
        m_bytes_in_memory += bytes;
        if (m_bytes_in_memory >= most_bytes_in_memory) {
            if (syncfs(written.get()) != 0) {
                throw last_error("write back");
            }
            m_bytes_in_memory = 0;
        }
    }

    void write_back() const {
        const OpenFile folder(m_root, O_RDONLY | O_DIRECTORY);
        if (!folder.is_open() || syncfs(folder.get()) != 0) {
            throw last_error("write back");
        }
    }

    static void write_all(const OpenFile& target, std::span<const char> bytes, const std::string& name) {
        while (!bytes.empty()) {
            const ssize_t count = ::write(target.get(), bytes.data(), bytes.size());
            if (count >= 0) {
                bytes = bytes.subspan(static_cast<std::size_t>(count));
            } else if (errno == ENOSPC) {
                throw Refusal({ErrorKind::no_space_for_files});
            } else if (errno == EFBIG) {
                throw Refusal({ErrorKind::file_too_large, name});
            } else if (errno != EINTR) {
                throw last_error("write");
            }
        }
    }

    // Children before the folders they are in; what is there must be what was seen, and a folder must be empty.
    void delete_entries(std::span<const int> on_drive) {
        Removals removals;
        for (const int entry : on_drive) {
            // A stop would leave the new names in a work folder, for the next run to find: only when none waits.
            if (m_parked_in.empty()) {
                stop_if_asked();
            }
            report(WritePhase::deleting, seen(entry).name);
            delete_entry(entry, removals);
            ++m_counts.entries_deleted;
        }
        removals.write_back();
    }

    void delete_entry(int on_drive, Removals& removals) {
        if (!is_as_seen(on_drive)) {
            throw Refusal({ErrorKind::changed});
        }
        try {
            removals.remove(path_to_delete(on_drive), seen(on_drive).folder);
        } catch (const std::system_error& error) {
            // A folder that holds something now is not the one that was seen.
            if (error.code() == std::errc::directory_not_empty) {
                throw Refusal({ErrorKind::changed});
            }
            throw;
        }
        location(m_entry_of_seen.at(on_drive)).exists = false;
    }

    [[nodiscard]] fs::path path_to_delete(int on_drive) {
        return m_work_folders_are_empty ? path_now(m_entry_of_seen.at(on_drive)) : m_root / readable_path_of(m_seen, on_drive);
    }

    [[nodiscard]] bool is_as_seen(int on_drive) {
        const DriveEntry& listed = seen(on_drive);
        const auto copied = m_dates_of_copies.find(on_drive);
        const std::int64_t modified = copied == m_dates_of_copies.end() ? listed.modified : copied->second;
        struct stat status{};
        return lstat(path_to_delete(on_drive).c_str(), &status) == 0 && S_ISDIR(status.st_mode) == listed.folder &&
               (listed.folder || (std::cmp_equal(status.st_size, listed.size) && status.st_mtim.tv_sec == modified));
    }

    // A top folder of one of our names is the user's by what it holds: one that this plan empties is hidden from then on.
    [[nodiscard]] Names names_to_set(int folder) const {
        Names names = names_of(folder);
        if (folder == top_entry) {
            std::erase_if(names, [this](const std::string& name) { return is_left_by_copying(m_root / name); });
        }
        return names;
    }

    void order_folders() {
        for (const int entry : m_wanted) {
            if (!planned(entry).folder || device_of(path_now(entry)) != m_seen.device) {
                continue;
            }
            stop_if_asked();
            report(WritePhase::ordering);
            const Names wanted = names_to_set(entry);
            if (names_to_order(path_now(entry)) != wanted) {
                set_order(path_now(entry), wanted);
                ++m_counts.folders_reordered;
            }
        }
    }

    void read_back() {
        for (const int entry : m_wanted) {
            if (planned(entry).folder && device_of(path_now(entry)) == m_seen.device &&
                names_to_order(path_now(entry)) != names_to_set(entry)) {
                throw Refusal({ErrorKind::order_not_set, path_from_top(m_root, path_now(entry))});
            }
        }
        report(WritePhase::finishing);
    }

    fs::path m_root;
    const DriveContents& m_seen;
    // Its songs to convert get the converted files for their sources, or are left out.
    DrivePlan m_plan;
    const std::function<void(const WriteProgress&)>& m_report;
    const std::stop_token& m_stop;
    // The entries that hang on the top folder.
    std::vector<int> m_wanted;
    std::vector<Location> m_locations;
    // When arrange() comes to an entry.
    std::vector<std::size_t> m_turns;
    std::vector<std::uintmax_t> m_file_sizes;
    CopyFolder m_copies;
    // What the reading showed in the top folder: a folder of our names among it is the user's to the end of the write.
    Names m_listed_in_top;
    // TIDYSTK.TMP in the top folder, until it is removed.
    std::optional<LeftoverCopy> m_leftover;
    // It is not removed by this run.
    bool m_leftover_stays = false;
    // The files that may be on its clusters, and those that an interrupted run left in a rescue folder, by their places on
    // the drive.
    std::vector<int> m_sharers;
    std::vector<int> m_rescued;
    // Of the files that were copied anew, which may be others than the drive had: by their places on the drive.
    std::map<int, std::int64_t> m_dates_of_copies;
    // Every entry that an interrupted run left in a work folder is in its place.
    bool m_work_folders_are_empty = false;
    std::set<int> m_parked_in;
    // The late deletions have begun: an old file may be gone, and the copy of its name stays.
    bool m_deleting_late = false;
    // The entries of the drive by their place in the plan, those that go as well.
    std::map<int, int> m_entry_of_seen;
    // The entries to delete by their place on the drive: those that nothing replaces, and the others.
    std::vector<int> m_delete_first;
    std::vector<int> m_delete_after;
    // The names of those that are deleted last, in the folder (by its place in the plan) that they are in.
    std::set<std::pair<int, QString>> m_present_names;
    std::uintmax_t m_bytes_done = 0;
    std::uintmax_t m_bytes_total = 0;
    std::uintmax_t m_bytes_in_memory = 0;
    WriteCounts m_counts;
    // Where the converted songs wait until they are copied; removed with the writer.
    std::optional<ConversionFolder> m_conversions;
};

} // namespace

std::expected<WriteCounts, Error> write_drive(const fs::path& root, const DriveContents& seen, const DrivePlan& wanted,
                                              const std::function<void(const WriteProgress&)>& report,
                                              const std::stop_token& stop) {
    try {
        const fs::path real = checked_folder(root);
        const DriveLock drive(drive_root(real));
        remove_left_conversions();
        Writer writer(real, seen, wanted, report, stop);
        writer.check();
        try {
            WriteCounts counts = writer.write();
            drive.flush();
            return counts;
        } catch (const std::exception&) {
            writer.tidy_up();
            drive.try_flush();
            throw;
        }
    } catch (const std::exception&) {
        return std::unexpected(error_of_current_exception());
    }
}

} // namespace tidystick
